#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wrl/client.h>
#include <cmath>
#include <cstdio>
#include <vector>
#include <string>
using Microsoft::WRL::ComPtr;
static_assert(sizeof(void*) == 8, "run the 64-bit decoder");
static const GUID decoder = {0x32d186a7,0x218f,0x4c75,{0x88,0x76,0xdd,0x77,0x27,0x3a,0x89,0x99}};
static FILE *report;
static void check(HRESULT hr, const char *step) {
    if (FAILED(hr)) { fprintf(report, "%s failed 0x%08lx\n",step,(unsigned long)hr); throw hr; }
}
struct Output {
    UINT32 frames = 0;
    double energy = 0, real = 0, imag = 0;
    void read(IMFSample *sample) {
        ComPtr<IMFMediaBuffer> buf; BYTE *data; DWORD size;
        check(sample->ConvertToContiguousBuffer(&buf),"output buffer");
        check(buf->Lock(&data,nullptr,&size),"lock output");
        for (DWORD i=0; i+3<size; i+=4, ++frames) {
            double x = *reinterpret_cast<const short*>(data+i)/32768.0;
            double a = frames * (6.283185307179586*997.0/48000.0);
            real += x*cos(a); imag += x*sin(a); energy += x*x;
        }
        check(buf->Unlock(),"unlock output");
    }
};
static void receive(IMFTransform *m, Output &out) {
    MFT_OUTPUT_STREAM_INFO info{}; check(m->GetOutputStreamInfo(0,&info),"GetOutputStreamInfo");
    for(unsigned attempt=0; attempt<100; ++attempt) {
        ComPtr<IMFSample> sample;
        if (!(info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
            ComPtr<IMFMediaBuffer> b;
            check(MFCreateSample(&sample),"sample");
            check(MFCreateMemoryBuffer(info.cbSize>65536?info.cbSize:65536,&b),"output storage");
            check(sample->AddBuffer(b.Get()),"attach output");
        }
        MFT_OUTPUT_DATA_BUFFER data{0,sample.Get(),0,nullptr}; DWORD flags=0;
        HRESULT hr=m->ProcessOutput(0,1,&data,&flags);
        if(data.pEvents) data.pEvents->Release();
        if(!sample && data.pSample) sample.Attach(data.pSample);
        if(hr==MF_E_TRANSFORM_NEED_MORE_INPUT) return;
        check(hr,"ProcessOutput");
        if(!sample) check(E_UNEXPECTED,"missing output");
        out.read(sample.Get());
    }
    check(E_FAIL,"output loop limit");
}
static void run(const std::wstring &dir, bool packagedDecoder) {
    ComPtr<IMFTransform> m;
    if (packagedDecoder) {
        HMODULE dll=LoadLibraryW((dir+L"msauddecmft.dll").c_str());
        if (!dll) check(HRESULT_FROM_WIN32(GetLastError()),"load packaged decoder");
        using FactoryFn=HRESULT(WINAPI *)(REFCLSID,REFIID,void **);
        auto factoryFn=reinterpret_cast<FactoryFn>(GetProcAddress(dll,"DllGetClassObject"));
        if (!factoryFn) check(E_FAIL,"DllGetClassObject export");
        ComPtr<IClassFactory> factory;
        check(factoryFn(decoder,IID_PPV_ARGS(&factory)),"AAC factory");
        check(factory->CreateInstance(nullptr,IID_PPV_ARGS(&m)),"AAC instance");
    } else {
        check(CoCreateInstance(decoder,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&m)),"CoCreateInstance AAC");
    }
    fprintf(report,"AAC object created\n");
    FILE *f=_wfopen((dir+L"tone.aac").c_str(),L"rb"); if(!f) check(E_FAIL,"open tone.aac");
    std::vector<BYTE> bytes(4096);
    auto n=fread(bytes.data(),1,bytes.size(),f); bool eof=feof(f)!=0; fclose(f);
    if(!eof || n<8) check(E_FAIL,"fixture length"); bytes.resize(n);
    ComPtr<IMFMediaType> in; check(MFCreateMediaType(&in),"media type");
    check(in->SetGUID(MF_MT_MAJOR_TYPE,MFMediaType_Audio),"major type");
    check(in->SetGUID(MF_MT_SUBTYPE,MFAudioFormat_AAC),"AAC subtype");
    check(in->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND,48000),"rate");
    check(in->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS,2),"channels");
    check(in->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE,0),"raw access units");
    // HEAACWAVEINFO tail: raw AAC payload, unspecified profile, followed by AAC-LC ASC.
    BYTE user[]={0,0,0xfe,0,0,0,0,0,0,0,0,0,0x11,0x90};
    check(in->SetBlob(MF_MT_USER_DATA,user,sizeof(user)),"AudioSpecificConfig");
    check(m->SetInputType(0,in.Get(),0),"SetInputType");
    bool chosen=false;
    for(DWORD i=0;i<32 && !chosen;++i) {
        ComPtr<IMFMediaType> out; HRESULT hr=m->GetOutputAvailableType(0,i,&out);
        if(hr==MF_E_NO_MORE_TYPES) break; check(hr,"enumerate output");
        GUID sub{}; UINT32 bits=0,ch=0,rate=0;
        if(SUCCEEDED(out->GetGUID(MF_MT_SUBTYPE,&sub)) && sub==MFAudioFormat_PCM &&
           SUCCEEDED(out->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE,&bits)) && bits==16 &&
           SUCCEEDED(out->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS,&ch)) && ch==2 &&
           SUCCEEDED(out->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND,&rate)) && rate==48000) {
            check(m->SetOutputType(0,out.Get(),0),"SetOutputType"); chosen=true;
        }
    }
    if(!chosen) check(E_FAIL,"no 48 kHz stereo PCM16");
    check(m->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING,0),"begin streaming");
    check(m->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM,0),"start stream");
    Output output; unsigned packets=0;
    for(size_t p=0; p<bytes.size();) {
        if(p+7>n || bytes[p]!=0xff || bytes[p+1]!=0xf1) check(E_FAIL,"ADTS sync");
        size_t len=((bytes[p+3]&3)<<11)|(bytes[p+4]<<3)|(bytes[p+5]>>5);
        if(len<=7 || len>n-p) check(E_FAIL,"ADTS frame size");
        ComPtr<IMFSample> s; ComPtr<IMFMediaBuffer> b; BYTE *dst;
        check(MFCreateSample(&s),"input sample"); check(MFCreateMemoryBuffer((DWORD)len-7,&b),"input buffer");
        check(b->Lock(&dst,nullptr,nullptr),"lock input"); memcpy(dst,bytes.data()+p+7,len-7);
        check(b->Unlock(),"unlock input"); check(b->SetCurrentLength((DWORD)len-7),"set length");
        check(s->AddBuffer(b.Get()),"attach input"); check(s->SetSampleTime(packets*1024LL*10000000/48000),"sample time");
        check(s->SetSampleDuration(1024LL*10000000/48000),"sample duration");
        check(m->ProcessInput(0,s.Get(),0),"ProcessInput"); receive(m.Get(),output); p+=len; ++packets;
    }
    check(m->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM,0),"end stream");
    check(m->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN,0),"drain"); receive(m.Get(),output);
    double tonePower=(output.energy>0 && output.frames)?2*(output.real*output.real+output.imag*output.imag)/(output.energy*output.frames):0;
    fprintf(report,"frames=%u tone_energy_fraction=%.3f\n",output.frames,tonePower);
    if(output.frames<10000 || output.frames>16384 || tonePower<0.6) check(E_FAIL,"997 Hz reference tone");
    fprintf(report,"PASS decoded 997 Hz AAC-LC to stereo PCM\n");
}
int main(int argc, char **argv) {
    wchar_t path[MAX_PATH]; DWORD n=GetModuleFileNameW(nullptr,path,MAX_PATH);
    if(!n || n>=MAX_PATH) return 2;
    std::wstring dir(path); dir.resize(dir.find_last_of(L"\\/")+1);
    report=_wfopen((dir+L"result.txt").c_str(),L"wb"); if(!report) return 2;
    setvbuf(report,nullptr,_IONBF,0); fputs("64-bit AAC probe started\n",report);
    int status=0;
    try {
        check(CoInitializeEx(nullptr,COINIT_MULTITHREADED),"CoInitializeEx"); check(MFStartup(MF_VERSION),"MFStartup");
        run(dir,argc==2 && !strcmp(argv[1],"--packaged")); MFShutdown(); CoUninitialize();
    } catch (HRESULT) { status=1; }
    fclose(report); return status;
}
