// SPDX-License-Identifier: LGPL-2.1-or-later
// Synchronous Media Foundation transform for the x64 BCD Wine runtime.
#define NOMINMAX
#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <vector>
#include <new>
#include <mutex>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
}

using Microsoft::WRL::ComPtr;
static const GUID aacClass = {0x32d186a7, 0x218f, 0x4c75, {0x88, 0x76, 0xdd, 0x77, 0x27, 0x3a, 0x89, 0x99}};
static const GUID rawAac = {0xff, 0, 0x10, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};
static const GUID adts = {0x1600, 0, 0x10, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};
// The transform consumes exactly one raw AAC access unit or one ADTS frame per input sample.
static bool supported(const GUID &g) { return g == MFAudioFormat_AAC || g == rawAac || g == adts; }
static std::atomic<long> objects{0}, locks{0};
#define RETURN_FAILED(x)                                                                                     \
    do {                                                                                                     \
        HRESULT hr_ = (x);                                                                                   \
        if (FAILED(hr_))                                                                                     \
            return hr_;                                                                                      \
    } while (0)

static HRESULT cloneType(IMFMediaType *src, ComPtr<IMFMediaType> &dst) {
    ComPtr<IMFMediaType> copy;
    RETURN_FAILED(MFCreateMediaType(&copy));
    RETURN_FAILED(src->CopyAllItems(copy.Get()));
    dst = copy;
    return S_OK;
}

class Aac final : public IMFTransform {
    std::atomic<ULONG> refs{1};
    std::recursive_mutex mutex;
    ComPtr<IMFMediaType> input, output;
    AVCodecContext *codec = nullptr;
    AVFrame *frame = nullptr;
    SwrContext *swr = nullptr;
    AVChannelLayout previousLayout{};
    int previousRate = 0, previousFmt = -1;
    UINT32 inRate = 0, inChannels = 0, outRate = 0, outChannels = 0, bits = 0;
    bool floating = false, draining = false, adtsInput = false, timeKnown = false, discontinuity = false;
    LONGLONG time = 0;
    std::vector<BYTE> pcm;
    size_t cursor = 0;
    static constexpr DWORD maxInput = 1 << 20;
    void close() {
        avcodec_free_context(&codec);
        av_frame_free(&frame);
        swr_free(&swr);
        av_channel_layout_uninit(&previousLayout);
        previousRate = 0;
        previousFmt = -1;
        pcm.clear();
        cursor = 0;
        draining = false;
        timeKnown = false;
        discontinuity = false;
    }
    HRESULT open() {
        if (codec)
            return S_OK;
        if (!input || !output)
            return MF_E_TRANSFORM_TYPE_NOT_SET;
        const AVCodec *def = avcodec_find_decoder(AV_CODEC_ID_AAC);
        if (!def)
            return E_FAIL;
        codec = avcodec_alloc_context3(def);
        frame = av_frame_alloc();
        if (!codec || !frame) {
            close();
            return E_OUTOFMEMORY;
        }
        codec->sample_rate = inRate;
        av_channel_layout_default(&codec->ch_layout, (int)inChannels);
        UINT32 size = 0;
        if (SUCCEEDED(input->GetBlobSize(MF_MT_USER_DATA, &size)) && size > 0) {
            if (size > 65536) {
                close();
                return MF_E_INVALIDMEDIATYPE;
            }
            std::vector<BYTE> bytes(size);
            HRESULT hr = input->GetBlob(MF_MT_USER_DATA, bytes.data(), size, nullptr);
            if (FAILED(hr)) {
                close();
                return hr;
            }
            // MF_MT_USER_DATA for MFAudioFormat_AAC begins with the 12-byte HEAACWAVEINFO tail.
            GUID sub{};
            input->GetGUID(MF_MT_SUBTYPE, &sub);
            size_t offset = (sub == MFAudioFormat_AAC && size >= 12) ? 12 : 0;
            if (size > offset) {
                codec->extradata_size = (int)(size - offset);
                codec->extradata =
                    (uint8_t *)av_mallocz(codec->extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
                if (!codec->extradata) {
                    close();
                    return E_OUTOFMEMORY;
                }
                memcpy(codec->extradata, bytes.data() + offset, codec->extradata_size);
            }
        }
        // Some callers provide just rate and channels for raw AAC-LC.
        if (!adtsInput && !codec->extradata) {
            static const unsigned rates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                             22050, 16000, 12000, 11025, 8000,  7350};
            auto at = std::find(std::begin(rates), std::end(rates), inRate);
            if (at == std::end(rates) || inChannels > 6) {
                close();
                return MF_E_INVALIDMEDIATYPE;
            }
            unsigned config = (2u << 11) | (unsigned(at - rates) << 7) | (inChannels << 3);
            codec->extradata = (uint8_t *)av_mallocz(2 + AV_INPUT_BUFFER_PADDING_SIZE);
            if (!codec->extradata) {
                close();
                return E_OUTOFMEMORY;
            }
            codec->extradata[0] = BYTE(config >> 8);
            codec->extradata[1] = BYTE(config);
            codec->extradata_size = 2;
        }
        if (avcodec_open2(codec, def, nullptr) < 0) {
            close();
            return MF_E_INVALIDMEDIATYPE;
        }
        return S_OK;
    }
    HRESULT collect() {
        int ret;
        while ((ret = avcodec_receive_frame(codec, frame)) == 0) {
            if (!frame->ch_layout.nb_channels || frame->sample_rate <= 0 || frame->nb_samples > 16384)
                return E_FAIL;
            if (!swr || previousRate != frame->sample_rate || previousFmt != frame->format ||
                av_channel_layout_compare(&previousLayout, &frame->ch_layout) != 0) {
                swr_free(&swr);
                av_channel_layout_uninit(&previousLayout);
                AVChannelLayout dest{};
                av_channel_layout_default(&dest, outChannels);
                ret = swr_alloc_set_opts2(&swr, &dest, floating ? AV_SAMPLE_FMT_FLT : AV_SAMPLE_FMT_S16,
                                          outRate, &frame->ch_layout, (AVSampleFormat)frame->format,
                                          frame->sample_rate, 0, nullptr);
                av_channel_layout_uninit(&dest);
                if (ret < 0 || swr_init(swr) < 0 ||
                    av_channel_layout_copy(&previousLayout, &frame->ch_layout) < 0)
                    return E_FAIL;
                previousRate = frame->sample_rate;
                previousFmt = frame->format;
            }
            int capacity = swr_get_out_samples(swr, frame->nb_samples);
            size_t stride = outChannels * (bits / 8), start = pcm.size();
            if (capacity < 0 || capacity > 131072 || start > 8 * 1024 * 1024)
                return E_FAIL;
            pcm.resize(start + capacity * stride);
            uint8_t *dst = pcm.data() + start;
            int count =
                swr_convert(swr, &dst, capacity, (const uint8_t **)frame->extended_data, frame->nb_samples);
            av_frame_unref(frame);
            if (count < 0) {
                pcm.resize(start);
                return E_FAIL;
            }
            pcm.resize(start + count * stride);
        }
        return ret == AVERROR(EAGAIN) || ret == AVERROR_EOF ? S_OK : MF_E_INVALID_STREAM_DATA;
    }
    HRESULT getOutputType(DWORD index, IMFMediaType **v) {
        if (!input)
            return MF_E_TRANSFORM_TYPE_NOT_SET;
        if (index > 1)
            return MF_E_NO_MORE_TYPES;
        ComPtr<IMFMediaType> type;
        RETURN_FAILED(MFCreateMediaType(&type));
        UINT32 width = index == 0 ? 32 : 16;
        RETURN_FAILED(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio));
        RETURN_FAILED(type->SetGUID(MF_MT_SUBTYPE, index == 0 ? MFAudioFormat_Float : MFAudioFormat_PCM));
        RETURN_FAILED(type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, inChannels));
        RETURN_FAILED(type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, inRate));
        RETURN_FAILED(type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, width));
        RETURN_FAILED(type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, inChannels * width / 8));
        RETURN_FAILED(type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, inRate * inChannels * width / 8));
        RETURN_FAILED(type->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE));
        *v = type.Detach();
        return S_OK;
    }

  public:
    Aac() { ++objects; }
    ~Aac() {
        close();
        --objects;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **p) override {
        if (!p)
            return E_POINTER;
        *p = nullptr;
        if (iid != IID_IUnknown && iid != IID_IMFTransform)
            return E_NOINTERFACE;
        *p = static_cast<IMFTransform *>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG n = --refs;
        if (!n)
            delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE GetStreamLimits(DWORD *a, DWORD *b, DWORD *c, DWORD *d) override {
        if (!a || !b || !c || !d)
            return E_POINTER;
        *a = *b = *c = *d = 1;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStreamCount(DWORD *a, DWORD *b) override {
        if (!a || !b)
            return E_POINTER;
        *a = *b = 1;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStreamIDs(DWORD, DWORD *, DWORD, DWORD *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetInputStreamInfo(DWORD id, MFT_INPUT_STREAM_INFO *i) override {
        if (id)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!i)
            return E_POINTER;
        *i = {};
        i->dwFlags = MFT_INPUT_STREAM_WHOLE_SAMPLES | MFT_INPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetOutputStreamInfo(DWORD id, MFT_OUTPUT_STREAM_INFO *i) override {
        if (id)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!i)
            return E_POINTER;
        *i = {};
        i->dwFlags = MFT_OUTPUT_STREAM_WHOLE_SAMPLES;
        i->cbSize = 262144;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetAttributes(IMFAttributes **) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetInputStreamAttributes(DWORD, IMFAttributes **) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetOutputStreamAttributes(DWORD, IMFAttributes **) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE DeleteInputStream(DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE AddInputStreams(DWORD, DWORD *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetInputAvailableType(DWORD id, DWORD index, IMFMediaType **v) override {
        if (id)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!v)
            return E_POINTER;
        *v = nullptr;
        if (index > 2)
            return MF_E_NO_MORE_TYPES;
        ComPtr<IMFMediaType> t;
        RETURN_FAILED(MFCreateMediaType(&t));
        RETURN_FAILED(t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio));
        RETURN_FAILED(t->SetGUID(MF_MT_SUBTYPE, index == 0 ? MFAudioFormat_AAC : index == 1 ? rawAac : adts));
        *v = t.Detach();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetOutputAvailableType(DWORD id, DWORD index, IMFMediaType **v) override {
        std::lock_guard<std::recursive_mutex> g(mutex);
        if (id)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!v)
            return E_POINTER;
        *v = nullptr;
        return getOutputType(index, v);
    }
    HRESULT STDMETHODCALLTYPE SetInputType(DWORD id, IMFMediaType *t, DWORD flags) override {
        std::lock_guard<std::recursive_mutex> g(mutex);
        if (id)
            return MF_E_INVALIDSTREAMNUMBER;
        if (flags & ~MFT_SET_TYPE_TEST_ONLY)
            return E_INVALIDARG;
        if (!t) {
            if (!flags) {
                close();
                input.Reset();
                output.Reset();
            }
            return S_OK;
        }
        GUID major{}, sub{};
        UINT32 r = 0, c = 0, payload = 0;
        t->GetGUID(MF_MT_MAJOR_TYPE, &major);
        t->GetGUID(MF_MT_SUBTYPE, &sub);
        t->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &r);
        t->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &c);
        t->GetUINT32(MF_MT_AAC_PAYLOAD_TYPE, &payload);
        if (major != MFMediaType_Audio || !supported(sub) || r < 7350 || r > 192000 || !c || c > 8 ||
            payload > 1)
            return MF_E_INVALIDMEDIATYPE;
        if (flags)
            return S_OK;
        if (cursor < pcm.size())
            return MF_E_TRANSFORM_CANNOT_CHANGE_MEDIATYPE_WHILE_PROCESSING;
        RETURN_FAILED(cloneType(t, input));
        close();
        output.Reset();
        inRate = r;
        inChannels = c;
        adtsInput = sub == adts || payload == 1;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetOutputType(DWORD id, IMFMediaType *t, DWORD flags) override {
        std::lock_guard<std::recursive_mutex> g(mutex);
        if (id)
            return MF_E_INVALIDSTREAMNUMBER;
        if (flags & ~MFT_SET_TYPE_TEST_ONLY)
            return E_INVALIDARG;
        if (!t) {
            if (!flags) {
                close();
                output.Reset();
            }
            return S_OK;
        }
        if (!input)
            return MF_E_TRANSFORM_TYPE_NOT_SET;
        GUID major{}, sub{};
        UINT32 r = 0, c = 0, width = 0;
        t->GetGUID(MF_MT_MAJOR_TYPE, &major);
        t->GetGUID(MF_MT_SUBTYPE, &sub);
        t->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &width);
        t->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &r);
        t->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &c);
        if (major != MFMediaType_Audio ||
            !((sub == MFAudioFormat_PCM && width == 16) || (sub == MFAudioFormat_Float && width == 32)) ||
            r != inRate || (c != inChannels && c != 2 && c != 1))
            return MF_E_INVALIDMEDIATYPE;
        if (flags)
            return S_OK;
        if (cursor < pcm.size())
            return MF_E_TRANSFORM_CANNOT_CHANGE_MEDIATYPE_WHILE_PROCESSING;
        RETURN_FAILED(cloneType(t, output));
        close();
        outRate = r;
        outChannels = c;
        bits = width;
        floating = sub == MFAudioFormat_Float;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetInputCurrentType(DWORD id, IMFMediaType **t) override {
        std::lock_guard<std::recursive_mutex> g(mutex);
        if (id)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!t)
            return E_POINTER;
        *t = nullptr;
        return input ? input.CopyTo(t) : MF_E_TRANSFORM_TYPE_NOT_SET;
    }
    HRESULT STDMETHODCALLTYPE GetOutputCurrentType(DWORD id, IMFMediaType **t) override {
        std::lock_guard<std::recursive_mutex> g(mutex);
        if (id)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!t)
            return E_POINTER;
        *t = nullptr;
        return output ? output.CopyTo(t) : MF_E_TRANSFORM_TYPE_NOT_SET;
    }
    HRESULT STDMETHODCALLTYPE GetInputStatus(DWORD id, DWORD *v) override {
        std::lock_guard<std::recursive_mutex> g(mutex);
        if (id)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!v)
            return E_POINTER;
        *v = input && output && !draining && cursor == pcm.size() ? MFT_INPUT_STATUS_ACCEPT_DATA : 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetOutputStatus(DWORD *v) override {
        std::lock_guard<std::recursive_mutex> g(mutex);
        if (!v)
            return E_POINTER;
        *v = cursor < pcm.size() ? MFT_OUTPUT_STATUS_SAMPLE_READY : 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetOutputBounds(LONGLONG, LONGLONG) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ProcessEvent(DWORD, IMFMediaEvent *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ProcessMessage(MFT_MESSAGE_TYPE msg, ULONG_PTR) override try {
        std::lock_guard<std::recursive_mutex> g(mutex);
        if (msg == MFT_MESSAGE_COMMAND_FLUSH || msg == MFT_MESSAGE_NOTIFY_END_STREAMING)
            close();
        if (msg == MFT_MESSAGE_COMMAND_DRAIN && codec && !draining) {
            int ret = avcodec_send_packet(codec, nullptr);
            if (ret < 0 && ret != AVERROR_EOF)
                return E_FAIL;
            draining = true;
            RETURN_FAILED(collect());
            if (swr) {
                int cap = swr_get_out_samples(swr, 0);
                if (cap > 0 && cap <= 131072) {
                    size_t start = pcm.size(), stride = outChannels * (bits / 8);
                    pcm.resize(start + cap * stride);
                    uint8_t *dst = pcm.data() + start;
                    int got = swr_convert(swr, &dst, cap, nullptr, 0);
                    pcm.resize(start + (got > 0 ? got : 0) * stride);
                    if (got < 0)
                        return E_FAIL;
                }
            }
        }
        if (msg == MFT_MESSAGE_NOTIFY_START_OF_STREAM && draining)
            close();
        return S_OK;
    } catch (const std::bad_alloc &) {
        return E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE ProcessInput(DWORD id, IMFSample *s, DWORD flags) override try {
        std::lock_guard<std::recursive_mutex> g(mutex);
        if (id)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!s)
            return E_POINTER;
        if (flags)
            return E_INVALIDARG;
        if (draining || cursor < pcm.size())
            return MF_E_NOTACCEPTING;
        RETURN_FAILED(open());
        ComPtr<IMFMediaBuffer> b;
        RETURN_FAILED(s->ConvertToContiguousBuffer(&b));
        DWORD n = 0;
        RETURN_FAILED(b->GetCurrentLength(&n));
        if (!n || n > maxInput)
            return MF_E_INVALID_STREAM_DATA;
        AVPacket *pkt = av_packet_alloc();
        if (!pkt)
            return E_OUTOFMEMORY;
        if (av_new_packet(pkt, n) < 0) {
            av_packet_free(&pkt);
            return E_OUTOFMEMORY;
        }
        BYTE *data;
        DWORD actual = 0;
        HRESULT hr = b->Lock(&data, nullptr, &actual);
        if (FAILED(hr)) {
            av_packet_free(&pkt);
            return hr;
        }
        if (actual == n)
            memcpy(pkt->data, data, n);
        b->Unlock();
        int ret = actual == n ? avcodec_send_packet(codec, pkt) : AVERROR_INVALIDDATA;
        av_packet_free(&pkt);
        if (ret < 0)
            return MF_E_INVALID_STREAM_DATA;
        pcm.clear();
        cursor = 0;
        LONGLONG pts;
        if (SUCCEEDED(s->GetSampleTime(&pts))) {
            time = pts;
            timeKnown = true;
        }
        UINT32 disc = 0;
        if (SUCCEEDED(s->GetUINT32(MFSampleExtension_Discontinuity, &disc)) && disc)
            discontinuity = true;
        return collect();
    } catch (const std::bad_alloc &) {
        return E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE ProcessOutput(DWORD flags, DWORD count, MFT_OUTPUT_DATA_BUFFER *outs,
                                            DWORD *status) override {
        std::lock_guard<std::recursive_mutex> g(mutex);
        if (!outs || !status)
            return E_POINTER;
        if (flags || count != 1)
            return E_INVALIDARG;
        if (!input || !output)
            return MF_E_TRANSFORM_TYPE_NOT_SET;
        if (outs[0].dwStreamID)
            return MF_E_INVALIDSTREAMNUMBER;
        *status = 0;
        outs[0].dwStatus = 0;
        outs[0].pEvents = nullptr;
        if (cursor == pcm.size())
            return MF_E_TRANSFORM_NEED_MORE_INPUT;
        IMFSample *s = outs[0].pSample;
        if (!s)
            return E_INVALIDARG;
        ComPtr<IMFMediaBuffer> b;
        RETURN_FAILED(s->GetBufferByIndex(0, &b));
        BYTE *dst;
        DWORD cap;
        RETURN_FAILED(b->Lock(&dst, &cap, nullptr));
        size_t stride = outChannels * (bits / 8);
        size_t n = std::min<size_t>(cap, pcm.size() - cursor);
        n -= n % stride;
        if (!n) {
            b->Unlock();
            return MF_E_BUFFERTOOSMALL;
        }
        memcpy(dst, pcm.data() + cursor, n);
        b->Unlock();
        RETURN_FAILED(b->SetCurrentLength((DWORD)n));
        LONGLONG duration = (n / stride) * 10000000ULL / outRate;
        s->SetSampleDuration(duration);
        if (timeKnown) {
            s->SetSampleTime(time);
            time += duration;
        }
        if (discontinuity) {
            s->SetUINT32(MFSampleExtension_Discontinuity, TRUE);
            discontinuity = false;
        }
        cursor += n;
        if (cursor < pcm.size())
            outs[0].dwStatus = MFT_OUTPUT_DATA_BUFFER_INCOMPLETE;
        return S_OK;
    }
};
class Factory final : public IClassFactory {
  public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **p) override {
        if (!p)
            return E_POINTER;
        *p = nullptr;
        if (iid != IID_IClassFactory && iid != IID_IUnknown)
            return E_NOINTERFACE;
        *p = this;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override {
        ++locks;
        return 2;
    }
    ULONG STDMETHODCALLTYPE Release() override {
        --locks;
        return 1;
    }
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown *outer, REFIID iid, void **p) override {
        if (!p)
            return E_POINTER;
        *p = nullptr;
        if (outer)
            return CLASS_E_NOAGGREGATION;
        auto obj = new (std::nothrow) Aac();
        if (!obj)
            return E_OUTOFMEMORY;
        HRESULT hr = obj->QueryInterface(iid, p);
        obj->Release();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL lock) override {
        if (lock)
            ++locks;
        else
            --locks;
        return S_OK;
    }
};
static Factory factory;
extern "C" __declspec(dllexport) HRESULT WINAPI DllGetClassObject(REFCLSID c, REFIID i, void **p) {
    if (!p)
        return E_POINTER;
    *p = nullptr;
    return c == aacClass ? factory.QueryInterface(i, p) : CLASS_E_CLASSNOTAVAILABLE;
}
extern "C" __declspec(dllexport) HRESULT WINAPI DllCanUnloadNow() {
    return objects == 0 && locks == 0 ? S_OK : S_FALSE;
}
