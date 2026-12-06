// SPDX-License-Identifier: LGPL-2.1-or-later
#define NOMINMAX
#include "mf-common.h"
#include <mferror.h>
#include <algorithm>
#include <cstdio>
#include <mutex>
#include <vector>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

static const GUID h264Class = {0x62ce7e72, 0x4c71, 0x4d20, {0xb1, 0x5d, 0x45, 0x28, 0x31, 0xa8, 0x7d, 0x9d}};
struct Format {
    const GUID *sub;
    AVPixelFormat pixel;
    bool swapUV;
};
static const Format formats[] = {{&MFVideoFormat_NV12, AV_PIX_FMT_NV12, false},
                                 {&MFVideoFormat_I420, AV_PIX_FMT_YUV420P, false},
                                 {&MFVideoFormat_IYUV, AV_PIX_FMT_YUV420P, false},
                                 {&MFVideoFormat_YV12, AV_PIX_FMT_YUV420P, true},
                                 {&MFVideoFormat_YUY2, AV_PIX_FMT_YUYV422, false}};
static bool validSize(UINT32 w, UINT32 h) {
    return w >= 2 && h >= 2 && !(w % 2) && !(h % 2) && w <= 8192 && h <= 8192 && uint64_t(w) * h <= 33554432;
}
static void trace(const char *msg) { OutputDebugStringA(msg); }
static bool annexB(const uint8_t *p, size_t n) {
    return n >= 3 && !p[0] && !p[1] && (p[2] == 1 || (n >= 4 && !p[2] && p[3] == 1));
}
// AVCDecoderConfigurationRecord -> Annex B SPS/PPS. Samples then use one packet format throughout libavcodec.
static bool sequenceHeader(const std::vector<uint8_t> &raw, std::vector<uint8_t> &out, unsigned &lengthSize) {
    out.clear();
    lengthSize = 0;
    if (raw.empty())
        return true;
    if (annexB(raw.data(), raw.size())) {
        out = raw;
        return true;
    }
    if (raw.size() < 7 || raw[0] != 1)
        return false;
    lengthSize = (raw[4] & 3) + 1;
    size_t off = 6;
    auto append = [&](unsigned count) {
        while (count--) {
            if (off + 2 > raw.size())
                return false;
            unsigned len = (raw[off] << 8) | raw[off + 1];
            off += 2;
            if (!len || len > raw.size() - off)
                return false;
            out.insert(out.end(), {0, 0, 0, 1});
            out.insert(out.end(), raw.begin() + off, raw.begin() + off + len);
            off += len;
        }
        return true;
    };
    if (!append(raw[5] & 31) || off >= raw.size())
        return false;
    unsigned pps = raw[off++];
    return append(pps);
}
static bool unpack(const uint8_t *p, size_t n, unsigned lengthSize, std::vector<uint8_t> &out) {
    size_t off = 0;
    while (off < n) {
        if (n - off < lengthSize)
            return false;
        uint32_t len = 0;
        for (unsigned i = 0; i < lengthSize; ++i)
            len = (len << 8) | p[off++];
        if (!len || len > n - off || out.size() + len + 4 > 64u * 1024 * 1024)
            return false;
        out.insert(out.end(), {0, 0, 0, 1});
        out.insert(out.end(), p + off, p + off + len);
        off += len;
    }
    return !out.empty();
}
class BufferRead {
    IMFMediaBuffer *buffer;

  public:
    BYTE *data = nullptr;
    DWORD size = 0;
    bool locked = false;
    explicit BufferRead(IMFMediaBuffer *b) : buffer(b) {}
    HRESULT lock() {
        auto hr = buffer->Lock(&data, nullptr, &size);
        locked = SUCCEEDED(hr);
        return hr;
    }
    ~BufferRead() {
        if (locked)
            buffer->Unlock();
    }
};
class Video final : public IMFTransform {
    std::atomic<ULONG> refs{1};
    std::mutex mutex;
    ComPtr<IMFMediaType> input, output;
    ComPtr<IMFAttributes> attrs;
    AVCodecContext *codec = nullptr;
    AVFrame *frame = nullptr;
    SwsContext *scale = nullptr;
    unsigned width = 320, height = 240, lengthSize = 0;
    UINT32 fpsN = 30, fpsD = 1, parN = 1, parD = 1;
    const Format *fmt = nullptr;
    bool ready = false, change = false, draining = false, endSent = false, wroteFrame = false;
    bool discontinuity = true;
    DWORD stride = 0;
    size_t imageSize() const {
        return fmt && fmt->pixel == AV_PIX_FMT_YUYV422 ? size_t(stride) * height
                                                       : size_t(stride) * height * 3 / 2;
    }
    void close() {
        av_frame_free(&frame);
        avcodec_free_context(&codec);
        sws_freeContext(scale);
        scale = nullptr;
        ready = draining = endSent = change = wroteFrame = false;
        discontinuity = true;
    }
    HRESULT open() {
        if (codec)
            return S_OK;
        if (!input)
            return MF_E_TRANSFORM_TYPE_NOT_SET;
        std::vector<uint8_t> header, config;
        UINT32 len = 0;
        if (SUCCEEDED(input->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &len)) && len) {
            if (len > 1024 * 1024)
                return MF_E_INVALIDMEDIATYPE;
            header.resize(len);
            RETURN_FAILED(input->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, header.data(), len, nullptr));
        }
        if (!sequenceHeader(header, config, lengthSize))
            return MF_E_INVALIDMEDIATYPE;
        const AVCodec *def = avcodec_find_decoder(AV_CODEC_ID_H264);
        if (!def)
            return E_FAIL;
        codec = avcodec_alloc_context3(def);
        frame = av_frame_alloc();
        if (!codec || !frame) {
            close();
            return E_OUTOFMEMORY;
        }
        codec->pkt_timebase = {1, 10000000};
        codec->max_pixels = 33554432;
        codec->thread_count = 3;
        codec->thread_type = FF_THREAD_SLICE | FF_THREAD_FRAME;
        if (!config.empty()) {
            codec->extradata = (uint8_t *)av_mallocz(config.size() + AV_INPUT_BUFFER_PADDING_SIZE);
            if (!codec->extradata) {
                close();
                return E_OUTOFMEMORY;
            }
            memcpy(codec->extradata, config.data(), config.size());
            codec->extradata_size = (int)config.size();
        }
        if (avcodec_open2(codec, def, nullptr) < 0) {
            close();
            return MF_E_INVALIDMEDIATYPE;
        }
        return S_OK;
    }
    HRESULT next() {
        if (ready)
            return S_OK;
        if (!codec)
            return MF_E_TRANSFORM_NEED_MORE_INPUT;
        if (draining && !endSent) {
            int r = avcodec_send_packet(codec, nullptr);
            if (r == 0 || r == AVERROR_EOF)
                endSent = true;
            else if (r != AVERROR(EAGAIN))
                return MF_E_INVALID_STREAM_DATA;
        }
        int r = avcodec_receive_frame(codec, frame);
        if (r == AVERROR(EAGAIN) || r == AVERROR_EOF)
            return MF_E_TRANSFORM_NEED_MORE_INPUT;
        if (r < 0 || !validSize(frame->width, frame->height))
            return MF_E_INVALID_STREAM_DATA;
        ready = true;
        if (width != (unsigned)frame->width || height != (unsigned)frame->height) {
            width = frame->width;
            height = frame->height;
            change = true;
        }
        return S_OK;
    }
    HRESULT mediaType(const Format &f, IMFMediaType **v) {
        ComPtr<IMFMediaType> t;
        RETURN_FAILED(MFCreateMediaType(&t));
        RETURN_FAILED(t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
        RETURN_FAILED(t->SetGUID(MF_MT_SUBTYPE, *f.sub));
        RETURN_FAILED(MFSetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, width, height));
        RETURN_FAILED(MFSetAttributeRatio(t.Get(), MF_MT_FRAME_RATE, fpsN, fpsD));
        RETURN_FAILED(MFSetAttributeRatio(t.Get(), MF_MT_PIXEL_ASPECT_RATIO, parN, parD));
        RETURN_FAILED(t->SetUINT32(MF_MT_DEFAULT_STRIDE, f.pixel == AV_PIX_FMT_YUYV422 ? width * 2 : width));
        RETURN_FAILED(t->SetUINT32(MF_MT_SAMPLE_SIZE, av_image_get_buffer_size(f.pixel, width, height, 1)));
        RETURN_FAILED(t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
        RETURN_FAILED(t->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE));
        RETURN_FAILED(t->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE));
        *v = t.Detach();
        return S_OK;
    }
    HRESULT pixels(BYTE *dst) {
        uint8_t *planes[4] = {dst, nullptr, nullptr, nullptr};
        int pitch[4] = {(int)stride, 0, 0, 0};
        if (fmt->pixel != AV_PIX_FMT_YUYV422) {
            planes[1] = dst + size_t(stride) * height;
            pitch[1] = fmt->pixel == AV_PIX_FMT_NV12 ? stride : stride / 2;
            if (fmt->pixel == AV_PIX_FMT_YUV420P) {
                planes[2] = planes[1] + size_t(pitch[1]) * height / 2;
                pitch[2] = pitch[1];
                if (fmt->swapUV)
                    std::swap(planes[1], planes[2]);
            }
        }
        scale = sws_getCachedContext(scale, width, height, (AVPixelFormat)frame->format, width, height,
                                     fmt->pixel, SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!scale)
            return E_OUTOFMEMORY;
        return sws_scale(scale, frame->data, frame->linesize, 0, height, planes, pitch) == (int)height
                   ? S_OK
                   : E_FAIL;
    }

  public:
    Video() { ++objects; }
    ~Video() {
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
        auto n = --refs;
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
        std::lock_guard<std::mutex> g(mutex);
        *i = {};
        i->dwFlags = MFT_OUTPUT_STREAM_WHOLE_SAMPLES | MFT_OUTPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER |
                     MFT_OUTPUT_STREAM_FIXED_SAMPLE_SIZE | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES;
        i->cbSize = fmt ? (DWORD)imageSize() : width * height * 2;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetAttributes(IMFAttributes **v) override {
        if (!v)
            return E_POINTER;
        std::lock_guard<std::mutex> g(mutex);
        if (!attrs) {
            RETURN_FAILED(MFCreateAttributes(&attrs, 2));
            RETURN_FAILED(attrs->SetUINT32(MF_SA_D3D_AWARE, FALSE));
        }
        return attrs.CopyTo(v);
    }
    HRESULT STDMETHODCALLTYPE GetInputStreamAttributes(DWORD, IMFAttributes **) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetOutputStreamAttributes(DWORD, IMFAttributes **) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE DeleteInputStream(DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE AddInputStreams(DWORD, DWORD *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetInputAvailableType(DWORD id, DWORD ix, IMFMediaType **v) override {
        if (id)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!v)
            return E_POINTER;
        *v = nullptr;
        if (ix >= 2)
            return MF_E_NO_MORE_TYPES;
        ComPtr<IMFMediaType> t;
        RETURN_FAILED(MFCreateMediaType(&t));
        RETURN_FAILED(t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
        RETURN_FAILED(t->SetGUID(MF_MT_SUBTYPE, ix ? MFVideoFormat_H264_ES : MFVideoFormat_H264));
        *v = t.Detach();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetOutputAvailableType(DWORD id, DWORD ix, IMFMediaType **v) override {
        if (id)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!v)
            return E_POINTER;
        *v = nullptr;
        std::lock_guard<std::mutex> g(mutex);
        if (!input)
            return MF_E_TRANSFORM_TYPE_NOT_SET;
        if (ix >= std::size(formats))
            return MF_E_NO_MORE_TYPES;
        return mediaType(formats[ix], v);
    }
    HRESULT STDMETHODCALLTYPE SetInputType(DWORD id, IMFMediaType *t, DWORD flags) override {
        if (id)
            return MF_E_INVALIDSTREAMNUMBER;
        if (flags & ~MFT_SET_TYPE_TEST_ONLY)
            return E_INVALIDARG;
        std::lock_guard<std::mutex> g(mutex);
        if (!t) {
            if (!flags) {
                close();
                input.Reset();
                output.Reset();
                fmt = nullptr;
            }
            return S_OK;
        }
        GUID major{}, sub{};
        t->GetGUID(MF_MT_MAJOR_TYPE, &major);
        t->GetGUID(MF_MT_SUBTYPE, &sub);
        if (major != MFMediaType_Video || (sub != MFVideoFormat_H264 && sub != MFVideoFormat_H264_ES))
            return MF_E_INVALIDMEDIATYPE;
        UINT32 w = 0, h = 0;
        if (FAILED(MFGetAttributeSize(t, MF_MT_FRAME_SIZE, &w, &h))) {
            w = 320;
            h = 240;
        }
        if (!validSize(w, h))
            return MF_E_INVALIDMEDIATYPE;
        if (flags)
            return S_OK;
        if (ready)
            return MF_E_TRANSFORM_CANNOT_CHANGE_MEDIATYPE_WHILE_PROCESSING;
        RETURN_FAILED(cloneType(t, input));
        close();
        output.Reset();
        fmt = nullptr;
        width = w;
        height = h;
        if (FAILED(MFGetAttributeRatio(t, MF_MT_FRAME_RATE, &fpsN, &fpsD)) || !fpsN || !fpsD) {
            fpsN = 30;
            fpsD = 1;
        }
        if (FAILED(MFGetAttributeRatio(t, MF_MT_PIXEL_ASPECT_RATIO, &parN, &parD)) || !parN || !parD) {
            parN = parD = 1;
        }
        trace("[BCD H264] accepted compressed video");
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetOutputType(DWORD id, IMFMediaType *t, DWORD flags) override {
        if (id)
            return MF_E_INVALIDSTREAMNUMBER;
        if (flags & ~MFT_SET_TYPE_TEST_ONLY)
            return E_INVALIDARG;
        std::lock_guard<std::mutex> g(mutex);
        if (!t) {
            if (!flags) {
                output.Reset();
                fmt = nullptr;
            }
            return S_OK;
        }
        if (!input)
            return MF_E_TRANSFORM_TYPE_NOT_SET;
        GUID major{}, sub{};
        t->GetGUID(MF_MT_MAJOR_TYPE, &major);
        t->GetGUID(MF_MT_SUBTYPE, &sub);
        auto f = std::find_if(std::begin(formats), std::end(formats),
                              [&](const Format &val) { return sub == *val.sub; });
        UINT32 w = 0, h = 0;
        if (major != MFMediaType_Video || f == std::end(formats) ||
            (SUCCEEDED(MFGetAttributeSize(t, MF_MT_FRAME_SIZE, &w, &h)) && (w != width || h != height)))
            return MF_E_INVALIDMEDIATYPE;
        DWORD pitch = f->pixel == AV_PIX_FMT_YUYV422 ? width * 2 : width;
        UINT32 requested = pitch;
        t->GetUINT32(MF_MT_DEFAULT_STRIDE, &requested);
        if (requested < pitch || requested > 32768 || (requested & 1))
            return MF_E_INVALIDMEDIATYPE;
        if (flags)
            return S_OK;
        RETURN_FAILED(cloneType(t, output));
        fmt = f;
        stride = requested;
        change = false;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetInputCurrentType(DWORD id, IMFMediaType **t) override {
        if (id)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!t)
            return E_POINTER;
        *t = nullptr;
        std::lock_guard<std::mutex> g(mutex);
        return input ? input.CopyTo(t) : MF_E_TRANSFORM_TYPE_NOT_SET;
    }
    HRESULT STDMETHODCALLTYPE GetOutputCurrentType(DWORD id, IMFMediaType **t) override {
        if (id)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!t)
            return E_POINTER;
        *t = nullptr;
        std::lock_guard<std::mutex> g(mutex);
        return output ? output.CopyTo(t) : MF_E_TRANSFORM_TYPE_NOT_SET;
    }
    HRESULT STDMETHODCALLTYPE GetInputStatus(DWORD id, DWORD *v) override {
        if (id)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!v)
            return E_POINTER;
        std::lock_guard<std::mutex> g(mutex);
        *v = input && output && !draining && !ready ? MFT_INPUT_STATUS_ACCEPT_DATA : 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetOutputStatus(DWORD *v) override {
        if (!v)
            return E_POINTER;
        std::lock_guard<std::mutex> g(mutex);
        *v = ready ? MFT_OUTPUT_STATUS_SAMPLE_READY : 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetOutputBounds(LONGLONG, LONGLONG) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ProcessEvent(DWORD, IMFMediaEvent *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ProcessMessage(MFT_MESSAGE_TYPE msg, ULONG_PTR param) override {
        std::lock_guard<std::mutex> g(mutex);
        if (msg == MFT_MESSAGE_SET_D3D_MANAGER && param)
            return E_NOTIMPL;
        if (msg == MFT_MESSAGE_COMMAND_FLUSH || msg == MFT_MESSAGE_NOTIFY_END_STREAMING ||
            (msg == MFT_MESSAGE_NOTIFY_START_OF_STREAM && draining))
            close();
        if (msg == MFT_MESSAGE_COMMAND_DRAIN)
            draining = true;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ProcessInput(DWORD id, IMFSample *s, DWORD flags) override try {
        if (id)
            return MF_E_INVALIDSTREAMNUMBER;
        if (!s)
            return E_POINTER;
        if (flags)
            return E_INVALIDARG;
        std::lock_guard<std::mutex> g(mutex);
        if (!input || !output)
            return MF_E_TRANSFORM_TYPE_NOT_SET;
        if (ready || draining)
            return MF_E_NOTACCEPTING;
        RETURN_FAILED(open());
        ComPtr<IMFMediaBuffer> b;
        RETURN_FAILED(s->ConvertToContiguousBuffer(&b));
        BufferRead buf(b.Get());
        RETURN_FAILED(buf.lock());
        if (!buf.size || buf.size > 32 * 1024 * 1024)
            return MF_E_INVALID_STREAM_DATA;
        const uint8_t *bytes = buf.data;
        size_t size = buf.size;
        std::vector<uint8_t> annex;
        if (lengthSize || !annexB(bytes, size)) {
            if (unpack(bytes, size, lengthSize ? lengthSize : 4, annex)) {
                bytes = annex.data();
                size = annex.size();
            } else if (!annexB(bytes, size))
                return MF_E_INVALID_STREAM_DATA;
        }
        AVPacket *pkt = av_packet_alloc();
        if (!pkt)
            return E_OUTOFMEMORY;
        if (av_new_packet(pkt, (int)size) < 0) {
            av_packet_free(&pkt);
            return E_OUTOFMEMORY;
        }
        memcpy(pkt->data, bytes, size);
        LONGLONG pts = 0, dur = 0;
        if (SUCCEEDED(s->GetSampleTime(&pts)))
            pkt->pts = pts;
        if (SUCCEEDED(s->GetSampleDuration(&dur)))
            pkt->duration = dur;
        UINT32 clean = 0;
        s->GetUINT32(MFSampleExtension_CleanPoint, &clean);
        if (clean)
            pkt->flags |= AV_PKT_FLAG_KEY;
        int ret = avcodec_send_packet(codec, pkt);
        av_packet_free(&pkt);
        if (ret == AVERROR(EAGAIN)) {
            auto pending = next();
            return SUCCEEDED(pending) ? MF_E_NOTACCEPTING : pending;
        }
        if (ret < 0)
            return MF_E_INVALID_STREAM_DATA;
        auto hr = next();
        return hr == MF_E_TRANSFORM_NEED_MORE_INPUT ? S_OK : hr;
    } catch (const std::bad_alloc &) {
        return E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE ProcessOutput(DWORD flags, DWORD count, MFT_OUTPUT_DATA_BUFFER *outs,
                                            DWORD *status) override try {
        if (!outs || !status)
            return E_POINTER;
        if (flags || count != 1)
            return E_INVALIDARG;
        std::lock_guard<std::mutex> g(mutex);
        if (!input || !fmt)
            return MF_E_TRANSFORM_TYPE_NOT_SET;
        auto &out = outs[0];
        if (out.dwStreamID)
            return MF_E_INVALIDSTREAMNUMBER;
        *status = 0;
        out.dwStatus = 0;
        out.pEvents = nullptr;
        RETURN_FAILED(next());
        if (change) {
            out.dwStatus = MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE;
            return MF_E_TRANSFORM_STREAM_CHANGE;
        }
        ComPtr<IMFSample> created;
        IMFSample *sample = out.pSample;
        ComPtr<IMFMediaBuffer> b;
        if (!sample) {
            RETURN_FAILED(MFCreateSample(&created));
            sample = created.Get();
            RETURN_FAILED(MFCreateMemoryBuffer((DWORD)imageSize(), &b));
            RETURN_FAILED(sample->AddBuffer(b.Get()));
        } else
            RETURN_FAILED(sample->GetBufferByIndex(0, &b));
        BYTE *dst = nullptr;
        DWORD cap = 0;
        RETURN_FAILED(b->Lock(&dst, &cap, nullptr));
        HRESULT hr = cap < imageSize() ? MF_E_BUFFERTOOSMALL : pixels(dst);
        b->Unlock();
        RETURN_FAILED(hr);
        RETURN_FAILED(b->SetCurrentLength((DWORD)imageSize()));
        if (frame->best_effort_timestamp != AV_NOPTS_VALUE)
            sample->SetSampleTime(frame->best_effort_timestamp);
        sample->SetSampleDuration(frame->duration > 0 ? frame->duration : LONGLONG(10000000) * fpsD / fpsN);
        sample->SetUINT32(MFSampleExtension_CleanPoint, (frame->flags & AV_FRAME_FLAG_KEY) != 0);
        sample->SetUINT32(MFSampleExtension_Discontinuity, discontinuity);
        discontinuity = false;
        if (created)
            out.pSample = created.Detach();
        av_frame_unref(frame);
        ready = false;
        if (!wroteFrame) {
            trace("[BCD H264] delivered first decoded frame");
            wroteFrame = true;
        }
        return S_OK;
    } catch (const std::bad_alloc &) {
        return E_OUTOFMEMORY;
    }
};
static Factory<Video> factory;
extern "C" __declspec(dllexport) HRESULT WINAPI DllGetClassObject(REFCLSID c, REFIID i, void **v) {
    if (!v)
        return E_POINTER;
    *v = nullptr;
    return c == h264Class ? factory.QueryInterface(i, v) : CLASS_E_CLASSNOTAVAILABLE;
}
