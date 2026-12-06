// Decode an Annex B clip in presentation order, including delayed B pictures.
// frames.txt records packet sizes/PTS and the FNV-1a checksum of each reference NV12 image.
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <mftransform.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdint>
#include <vector>
#include <array>
#include <string>
#include <algorithm>
using Microsoft::WRL::ComPtr;
static_assert(sizeof(void *) == 8, "x64 decoder probe");
static const GUID decoder = {0x62ce7e72, 0x4c71, 0x4d20, {0xb1, 0x5d, 0x45, 0x28, 0x31, 0xa8, 0x7d, 0x9d}};
static constexpr DWORD width = 96, height = 64, imageBytes = width * height * 3 / 2;
static FILE *report;
static void check(HRESULT hr, const char *op) {
    if (FAILED(hr)) {
        fprintf(report, "%s failed 0x%08lx\n", op, (unsigned long)hr);
        throw hr;
    }
}
static void selectNv12(IMFTransform *m) {
    for (DWORD i = 0; i < 32; ++i) {
        ComPtr<IMFMediaType> out;
        HRESULT hr = m->GetOutputAvailableType(0, i, &out);
        if (hr == MF_E_NO_MORE_TYPES)
            break;
        check(hr, "output enumeration");
        GUID sub{};
        if (SUCCEEDED(out->GetGUID(MF_MT_SUBTYPE, &sub)) && sub == MFVideoFormat_NV12) {
            check(m->SetOutputType(0, out.Get(), 0), "set NV12");
            return;
        }
    }
    check(MF_E_INVALIDMEDIATYPE, "NV12 unavailable");
}
static uint32_t hash(const BYTE *data, DWORD size) {
    uint32_t value = 2166136261u;
    for (DWORD i = 0; i < size; ++i)
        value = (value ^ data[i]) * 16777619u;
    return value;
}
struct Checker {
    std::array<unsigned, 12> expected{};
    unsigned seen = 0;
    void read(IMFSample *sample) {
        ComPtr<IMFMediaBuffer> b;
        check(sample->ConvertToContiguousBuffer(&b), "get pixels");
        std::vector<BYTE> pixels(imageBytes);
        ComPtr<IMF2DBuffer> surface;
        if (SUCCEEDED(b.As(&surface))) {
            DWORD n = 0;
            check(surface->GetContiguousLength(&n), "surface size");
            if (n != imageBytes)
                check(E_FAIL, "surface geometry");
            check(surface->ContiguousCopyTo(pixels.data(), n), "read surface");
        } else {
            BYTE *src;
            DWORD n;
            check(b->Lock(&src, nullptr, &n), "lock pixels");
            if (n != imageBytes) {
                b->Unlock();
                fprintf(report, "unexpected bytes=%lu\n", n);
                check(E_FAIL, "image geometry");
            }
            memcpy(pixels.data(), src, n);
            check(b->Unlock(), "unlock pixels");
        }
        unsigned h = hash(pixels.data(), imageBytes);
        if (seen >= expected.size() || h != expected[seen]) {
            fprintf(report, "frame %u got %08x expected %08x\n", seen, h,
                    seen < expected.size() ? expected[seen] : 0);
            check(E_FAIL, "image comparison");
        }
        ++seen;
    }
    void receive(IMFTransform *m) {
        for (unsigned tries = 0; tries < 32; ++tries) {
            MFT_OUTPUT_STREAM_INFO info{};
            check(m->GetOutputStreamInfo(0, &info), "GetOutputStreamInfo");
            ComPtr<IMFSample> sample;
            if (!(info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
                ComPtr<IMFMediaBuffer> storage;
                check(MFCreateSample(&sample), "sample");
                check(MFCreateAlignedMemoryBuffer(std::max<DWORD>(info.cbSize, imageBytes),
                                                  info.cbAlignment ? info.cbAlignment - 1 : 0, &storage),
                      "output storage");
                check(sample->AddBuffer(storage.Get()), "attach output");
            }
            MFT_OUTPUT_DATA_BUFFER out{0, sample.Get(), 0, nullptr};
            DWORD flags = 0;
            HRESULT hr = m->ProcessOutput(0, 1, &out, &flags);
            if (out.pEvents)
                out.pEvents->Release();
            if (!sample && out.pSample)
                sample.Attach(out.pSample);
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT)
                return;
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                selectNv12(m);
                continue;
            }
            check(hr, "ProcessOutput");
            if (!sample)
                check(E_FAIL, "no output sample");
            read(sample.Get());
        }
        check(E_FAIL, "output loop limit");
    }
};
static void run(const std::wstring &dir, bool packaged) {
    ComPtr<IMFTransform> m;
    if (packaged) {
        auto dll = LoadLibraryW((dir + L"msmpeg2vdec.dll").c_str());
        if (!dll)
            check(HRESULT_FROM_WIN32(GetLastError()), "load packaged H264");
        using GetFactory = HRESULT(WINAPI *)(REFCLSID, REFIID, void **);
        auto fn = reinterpret_cast<GetFactory>(GetProcAddress(dll, "DllGetClassObject"));
        if (!fn)
            check(E_FAIL, "factory export");
        ComPtr<IClassFactory> f;
        check(fn(decoder, IID_PPV_ARGS(&f)), "H264 factory");
        check(f->CreateInstance(nullptr, IID_PPV_ARGS(&m)), "H264 instance");
    } else
        check(CoCreateInstance(decoder, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&m)),
              "CoCreateInstance H264");
    fputs("H264 object created\n", report);
    ComPtr<IMFMediaType> in;
    check(MFCreateMediaType(&in), "media type");
    check(in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video), "video");
    check(in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264), "H264");
    check(MFSetAttributeSize(in.Get(), MF_MT_FRAME_SIZE, width, height), "geometry");
    check(MFSetAttributeRatio(in.Get(), MF_MT_FRAME_RATE, 12, 1), "frame rate");
    check(in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive), "interlace");
    check(m->SetInputType(0, in.Get(), 0), "SetInputType");
    selectNv12(m.Get());
    check(m->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0), "begin");
    check(m->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0), "start");
    FILE *index = _wfopen((dir + L"frames.txt").c_str(), L"r");
    FILE *clip = _wfopen((dir + L"clip.264").c_str(), L"rb");
    if (!index || !clip)
        check(E_FAIL, "open fixture");
    Checker c;
    std::array<unsigned, 12> lengths{}, pts{};
    for (size_t i = 0; i < c.expected.size(); ++i)
        if (fscanf(index, "%u %u %x", &lengths[i], &pts[i], &c.expected[i]) != 3)
            check(E_FAIL, "invalid index");
    fclose(index);
    for (size_t i = 0; i < lengths.size(); ++i) {
        unsigned n = lengths[i];
        if (!n || n > 65536)
            check(E_FAIL, "packet size");
        ComPtr<IMFSample> s;
        ComPtr<IMFMediaBuffer> b;
        check(MFCreateSample(&s), "input sample");
        check(MFCreateMemoryBuffer(n, &b), "input buffer");
        BYTE *dst;
        check(b->Lock(&dst, nullptr, nullptr), "lock input");
        auto got = fread(dst, 1, n, clip);
        b->Unlock();
        if (got != n)
            check(E_FAIL, "short fixture");
        check(b->SetCurrentLength(n), "packet length");
        check(s->AddBuffer(b.Get()), "attach input");
        check(s->SetSampleTime(pts[i] * 10000000LL / 12), "pts");
        check(s->SetSampleDuration(10000000LL / 12), "duration");
        if (!i)
            s->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
        check(m->ProcessInput(0, s.Get(), 0), "ProcessInput");
        c.receive(m.Get());
    }
    fclose(clip);
    check(m->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0), "end");
    check(m->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0), "drain");
    c.receive(m.Get());
    if (c.seen != 12) {
        fprintf(report, "frames=%u\n", c.seen);
        check(E_FAIL, "incomplete output");
    }
    fputs("PASS 12/12 NV12 frames, all pixel checksums match in display order\n", report);
}
int main(int argc, char **argv) {
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (!n || n >= MAX_PATH)
        return 2;
    std::wstring dir(path);
    dir.resize(dir.find_last_of(L"/\\") + 1);
    report = _wfopen((dir + L"result.txt").c_str(), L"wb");
    if (!report)
        return 2;
    setvbuf(report, nullptr, _IONBF, 0);
    fputs("64-bit H264 probe started\n", report);
    int result = 0;
    try {
        check(CoInitializeEx(nullptr, COINIT_MULTITHREADED), "COM");
        check(MFStartup(MF_VERSION), "MFStartup");
        run(dir, argc == 2 && !strcmp(argv[1], "--packaged"));
        MFShutdown();
        CoUninitialize();
    } catch (HRESULT) {
        result = 1;
    }
    fclose(report);
    return result;
}
