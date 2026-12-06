// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <windows.h>
#include <mfapi.h>
#include <mftransform.h>
#include <wrl/client.h>
#include <atomic>
#include <new>
using Microsoft::WRL::ComPtr;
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

template <class Decoder> class Factory final : public IClassFactory {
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
        auto obj = new (std::nothrow) Decoder();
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
extern "C" __declspec(dllexport) HRESULT WINAPI DllCanUnloadNow() {
    return objects == 0 && locks == 0 ? S_OK : S_FALSE;
}
