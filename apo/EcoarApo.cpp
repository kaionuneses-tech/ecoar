// Ecoar capture APO: adds the soundboard audio from the shared ring to the microphone stream.
// Two classes: one for the stream-effect slot (SFX, DEFAULT mode) and one for the mode-effect slot
// (MFX, RAW mode, which is how Discord captures). When the installer finds another effect in a slot
// (e.g. Windows' built-in effects), it saves that effect's CLSID in FxProperties and Ecoar "chains" it:
// the original effect is loaded inside Ecoar and does its usual processing, then Ecoar mixes on top.
// Structure (aggregation, registration, format checks) proven by beep-apo-spike/.
#include <windows.h>
#include <unknwn.h>
#include <olectl.h>
#include <propsys.h>
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <audiomediatype.h>
#include <audioenginebaseapo.h>
#include <new>
#include <string.h>
#include <wchar.h>
#include "Log.h"
#include "Mixer.h"
#include "RingReader.h"
#include "SharedRing.h"

// {5E0C2A91-3B7D-4C6E-9F18-A2D4B6C8E0F1}  stream effect (SFX); also the only class in Ecoar <= 1.0.4
static const CLSID CLSID_EcoarSfx = {0x5e0c2a91, 0x3b7d, 0x4c6e, {0x9f, 0x18, 0xa2, 0xd4, 0xb6, 0xc8, 0xe0, 0xf1}};
// {7A1D3C55-2B6E-4F80-9C1A-5D2E8F4B6A13}  mode effect (MFX)
static const CLSID CLSID_EcoarMfx = {0x7a1d3c55, 0x2b6e, 0x4f80, {0x9c, 0x1a, 0x5d, 0x2e, 0x8f, 0x4b, 0x6a, 0x13}};
// FxProperties keys where the installer saves the chained original effect: {kChainGuid},5 = SFX, ,6 = MFX.
// {8C3E5A3E-1E8B-4B54-9F7A-3C1F0E7A5C01}
static const GUID kChainGuid = {0x8c3e5a3e, 0x1e8b, 0x4b54, {0x9f, 0x7a, 0x3c, 0x1f, 0x0e, 0x7a, 0x5c, 0x01}};
static const wchar_t kCopyright[] = L"Ecoar (personal use)";

static HMODULE g_module = nullptr;
static volatile LONG g_objects = 0;
static volatile LONG g_locks = 0;

static bool GetFloat32Format(IAudioMediaType* t, UNCOMPRESSEDAUDIOFORMAT* out) {
    UNCOMPRESSEDAUDIOFORMAT f = {};
    if (!t || FAILED(t->GetUncompressedAudioFormat(&f))) return false;
    if (out) *out = f;
    return f.guidFormatType == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT && f.dwBytesPerSampleContainer == 4 &&
           f.dwSamplesPerFrame > 0 && f.fFramesPerSecond > 0;
}

// The audio engine creates APOs aggregated, so the object needs a non-delegating IUnknown
// (same vtable layout as IUnknown).
struct INonDelegatingUnknown {
    virtual HRESULT STDMETHODCALLTYPE NDQueryInterface(REFIID riid, void** ppv) = 0;
    virtual ULONG STDMETHODCALLTYPE NDAddRef() = 0;
    virtual ULONG STDMETHODCALLTYPE NDRelease() = 0;
};

class EcoarApo : public INonDelegatingUnknown,
                 public IAudioProcessingObject,
                 public IAudioProcessingObjectRT,
                 public IAudioProcessingObjectConfiguration,
                 public IAudioSystemEffects {
public:
    EcoarApo(IUnknown* outer, bool isMfx)
        : m_outer(outer ? outer : reinterpret_cast<IUnknown*>(static_cast<INonDelegatingUnknown*>(this))), m_isMfx(isMfx) {
        InterlockedIncrement(&g_objects);
    }
    ~EcoarApo() {
        ReleaseInner();
        delete[] m_scratch;
        InterlockedDecrement(&g_objects);
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override { return m_outer->QueryInterface(riid, ppv); }
    STDMETHODIMP_(ULONG) AddRef() override { return m_outer->AddRef(); }
    STDMETHODIMP_(ULONG) Release() override { return m_outer->Release(); }

    HRESULT STDMETHODCALLTYPE NDQueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown)) {
            *ppv = static_cast<INonDelegatingUnknown*>(this);
            NDAddRef();
            return S_OK;
        }
        if (riid == __uuidof(IAudioProcessingObject)) *ppv = static_cast<IAudioProcessingObject*>(this);
        else if (riid == __uuidof(IAudioProcessingObjectRT)) *ppv = static_cast<IAudioProcessingObjectRT*>(this);
        else if (riid == __uuidof(IAudioProcessingObjectConfiguration)) *ppv = static_cast<IAudioProcessingObjectConfiguration*>(this);
        else if (riid == __uuidof(IAudioSystemEffects)) *ppv = static_cast<IAudioSystemEffects*>(this);
        else { *ppv = nullptr; return E_NOINTERFACE; }
        reinterpret_cast<IUnknown*>(*ppv)->AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE NDAddRef() override { return InterlockedIncrement(&m_ref); }
    ULONG STDMETHODCALLTYPE NDRelease() override {
        ULONG r = InterlockedDecrement(&m_ref);
        if (r == 0) delete this;
        return r;
    }

    // IAudioProcessingObject
    STDMETHODIMP Reset() override {
        m_reader = ReaderState();
        return m_inner ? m_inner->Reset() : S_OK;
    }
    STDMETHODIMP GetLatency(HNSTIME* t) override {
        if (m_inner) return m_inner->GetLatency(t);
        if (!t) return E_POINTER;
        *t = 0;
        return S_OK;
    }
    STDMETHODIMP GetRegistrationProperties(APO_REG_PROPERTIES** pp) override {
        if (!pp) return E_POINTER;
        auto* p = static_cast<APO_REG_PROPERTIES*>(CoTaskMemAlloc(sizeof(APO_REG_PROPERTIES)));
        if (!p) return E_OUTOFMEMORY;
        ZeroMemory(p, sizeof(*p));
        p->clsid = m_isMfx ? CLSID_EcoarMfx : CLSID_EcoarSfx;
        p->Flags = APO_FLAG_DEFAULT;   // not in-place: a chained original effect may need separate buffers
        wcscpy_s(p->szFriendlyName, m_isMfx ? L"Ecoar Mic Mixer (RAW)" : L"Ecoar Mic Mixer");
        wcscpy_s(p->szCopyrightInfo, kCopyright);
        p->u32MajorVersion = 1;
        p->u32MinInputConnections = p->u32MaxInputConnections = 1;
        p->u32MinOutputConnections = p->u32MaxOutputConnections = 1;
        p->u32MaxInstances = 0xFFFFFFFF;
        p->u32NumAPOInterfaces = 1;
        p->iidAPOInterfaceList[0] = __uuidof(IAudioProcessingObject);
        *pp = p;
        return S_OK;
    }
    STDMETHODIMP Initialize(UINT32 cb, BYTE* data) override {
        ReleaseInner();
        CLSID original;
        if (data && cb >= sizeof(APOInitSystemEffects) &&
            ReadChainedClsid(reinterpret_cast<APOInitSystemEffects*>(data)->pAPOSystemEffectsProperties, &original))
            LoadInner(original, cb, data);
        return S_OK;
    }
    STDMETHODIMP IsInputFormatSupported(IAudioMediaType* o, IAudioMediaType* r, IAudioMediaType** s) override {
        return m_inner ? m_inner->IsInputFormatSupported(o, r, s) : CheckFormat(o, r, s);
    }
    STDMETHODIMP IsOutputFormatSupported(IAudioMediaType* o, IAudioMediaType* r, IAudioMediaType** s) override {
        return m_inner ? m_inner->IsOutputFormatSupported(o, r, s) : CheckFormat(o, r, s);
    }
    STDMETHODIMP GetInputChannelCount(UINT32* c) override {
        if (m_inner) return m_inner->GetInputChannelCount(c);
        if (!c) return E_POINTER;
        *c = m_channels;
        return S_OK;
    }

    // IAudioProcessingObjectConfiguration (not real-time: may allocate and log)
    STDMETHODIMP LockForProcess(UINT32 nIn, APO_CONNECTION_DESCRIPTOR** in, UINT32 nOut, APO_CONNECTION_DESCRIPTOR** out) override {
        if (nIn != 1 || nOut != 1 || !in || !in[0] || !out || !out[0]) return E_INVALIDARG;
        if (m_innerConfig) {
            HRESULT hr = m_innerConfig->LockForProcess(nIn, in, nOut, out);
            if (SUCCEEDED(hr)) m_innerLocked = true;
            else { LogLine("%s: chained effect LockForProcess failed hr=0x%08lx; continuing without it", Role(), (unsigned long)hr); ReleaseInner(); }
        }
        // Ecoar mixes into the output buffer, so its format decides whether we can mix.
        UNCOMPRESSEDAUDIOFORMAT f;
        m_mix = GetFloat32Format(out[0]->pFormat, &f);
        if (!m_mix) {
            LogLine("%s: output format is not float32; Ecoar will not mix%s", Role(), m_inner ? " (chained effect still runs)" : "");
            if (!m_inner) return APOERR_FORMAT_NOT_SUPPORTED;
            return S_OK;
        }
        m_channels = f.dwSamplesPerFrame;
        m_rate = static_cast<UINT32>(f.fFramesPerSecond);
        delete[] m_scratch;
        m_scratchFrames = out[0]->u32MaxFrameCount > in[0]->u32MaxFrameCount ? out[0]->u32MaxFrameCount : in[0]->u32MaxFrameCount;
        m_scratch = new (std::nothrow) float[m_scratchFrames];
        if (!m_scratch) return E_OUTOFMEMORY;
        m_reader = ReaderState();
        bool ok = m_ring.OpenOrCreate(m_rate, m_channels);
        LogLine("%s LockForProcess rate=%u ch=%u maxFrames=%u ring=%d backing=%ls chained=%d",
                Role(), m_rate, m_channels, m_scratchFrames, ok, m_ring.BackingName(), m_inner != nullptr);
        return S_OK;   // without a ring we still pass the mic through untouched
    }
    STDMETHODIMP UnlockForProcess() override {
        if (m_innerLocked) { m_innerConfig->UnlockForProcess(); m_innerLocked = false; }
        m_ring.Close();
        return S_OK;
    }

    // IAudioProcessingObjectRT: no allocation, no locks, no logging.
    STDMETHODIMP_(void) APOProcess(UINT32 nIn, APO_CONNECTION_PROPERTY** in, UINT32 nOut, APO_CONNECTION_PROPERTY** out) override {
        if (nIn < 1 || nOut < 1) return;
        APO_CONNECTION_PROPERTY* i = in[0];
        APO_CONNECTION_PROPERTY* o = out[0];
        if (m_innerRT) {
            m_innerRT->APOProcess(nIn, in, nOut, out);   // the original effect fills the output
        } else {
            const size_t samples = static_cast<size_t>(i->u32ValidFrameCount) * m_channels;
            float* src = reinterpret_cast<float*>(i->pBuffer);
            float* dst = reinterpret_cast<float*>(o->pBuffer);
            if (i->u32BufferFlags == BUFFER_SILENT) memset(dst, 0, samples * sizeof(float));
            else if (dst != src) memcpy(dst, src, samples * sizeof(float));
            o->u32ValidFrameCount = i->u32ValidFrameCount;
            o->u32BufferFlags = BUFFER_VALID;
        }

        EcoarRingHeader* hdr = m_ring.Header();
        const UINT32 frames = o->u32ValidFrameCount;
        if (!m_mix || !hdr || !m_scratch || frames > m_scratchFrames) return;
        InterlockedIncrement64(&hdr->heartbeat);
        const int64_t write = hdr->writeIndex;   // volatile read = acquire on MSVC x64 (/volatile:ms)
        if (ReadRing(m_ring.Data(), write, m_rate, m_reader, m_scratch, frames) == 0) return;
        float* dst = reinterpret_cast<float*>(o->pBuffer);
        if (o->u32BufferFlags == BUFFER_SILENT) memset(dst, 0, static_cast<size_t>(frames) * m_channels * sizeof(float));
        MixMono(dst, frames, m_channels, m_scratch);
        o->u32BufferFlags = BUFFER_VALID;
    }
    STDMETHODIMP_(UINT32) CalcInputFrames(UINT32 n) override { return m_innerRT ? m_innerRT->CalcInputFrames(n) : n; }
    STDMETHODIMP_(UINT32) CalcOutputFrames(UINT32 n) override { return m_innerRT ? m_innerRT->CalcOutputFrames(n) : n; }

private:
    const char* Role() const { return m_isMfx ? "MFX" : "SFX"; }

    bool ReadChainedClsid(IPropertyStore* fx, CLSID* clsid) {
        if (!fx) return false;
        PROPERTYKEY key = {kChainGuid, m_isMfx ? 6u : 5u};
        PROPVARIANT v;
        PropVariantInit(&v);
        bool ok = SUCCEEDED(fx->GetValue(key, &v)) && v.vt == VT_LPWSTR && v.pwszVal &&
                  SUCCEEDED(CLSIDFromString(v.pwszVal, clsid));
        PropVariantClear(&v);
        return ok;
    }

    void LoadInner(const CLSID& original, UINT32 cb, BYTE* data) {
        wchar_t name[64];
        StringFromGUID2(original, name, 64);
        HRESULT hr = CoCreateInstance(original, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&m_inner));
        if (SUCCEEDED(hr)) hr = m_inner->QueryInterface(IID_PPV_ARGS(&m_innerRT));
        if (SUCCEEDED(hr)) hr = m_inner->QueryInterface(IID_PPV_ARGS(&m_innerConfig));
        if (SUCCEEDED(hr)) {
            // Same init data, but naming the original effect as the APO being initialized.
            BYTE copy[512];
            if (cb > sizeof(copy)) hr = E_INVALIDARG;
            else {
                memcpy(copy, data, cb);
                reinterpret_cast<APOInitBaseStruct*>(copy)->clsid = original;
                hr = m_inner->Initialize(cb, copy);
            }
        }
        if (FAILED(hr)) {
            LogLine("%s: chained effect %ls could not be loaded hr=0x%08lx; continuing without it", Role(), name, (unsigned long)hr);
            ReleaseInner();
        } else {
            LogLine("%s: chained effect %ls loaded", Role(), name);
        }
    }

    void ReleaseInner() {
        if (m_innerLocked && m_innerConfig) m_innerConfig->UnlockForProcess();
        m_innerLocked = false;
        if (m_innerConfig) { m_innerConfig->Release(); m_innerConfig = nullptr; }
        if (m_innerRT) { m_innerRT->Release(); m_innerRT = nullptr; }
        if (m_inner) { m_inner->Release(); m_inner = nullptr; }
    }

    HRESULT CheckFormat(IAudioMediaType* opposite, IAudioMediaType* req, IAudioMediaType** sup) {
        if (!req || !sup) return E_POINTER;
        *sup = nullptr;
        UNCOMPRESSEDAUDIOFORMAT r, o;
        if (!GetFloat32Format(req, &r)) return APOERR_FORMAT_NOT_SUPPORTED;
        if (opposite && GetFloat32Format(opposite, &o) &&
            (o.dwSamplesPerFrame != r.dwSamplesPerFrame || o.fFramesPerSecond != r.fFramesPerSecond))
            return APOERR_FORMAT_NOT_SUPPORTED;   // input and output must match
        req->AddRef();
        *sup = req;
        return S_OK;
    }

    IUnknown* m_outer;   // not AddRef'd: the outer object owns us
    const bool m_isMfx;
    volatile LONG m_ref = 1;
    IAudioProcessingObject* m_inner = nullptr;
    IAudioProcessingObjectRT* m_innerRT = nullptr;
    IAudioProcessingObjectConfiguration* m_innerConfig = nullptr;
    bool m_innerLocked = false;
    bool m_mix = false;
    UINT32 m_channels = 1, m_rate = 48000;
    float* m_scratch = nullptr;
    UINT32 m_scratchFrames = 0;
    ReaderState m_reader;
    SharedRing m_ring;
};

class Factory : public IClassFactory {
public:
    explicit Factory(bool isMfx) : m_isMfx(isMfx) {}
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IClassFactory)) { *ppv = this; return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }   // static instance
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP CreateInstance(IUnknown* outer, REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (outer && riid != __uuidof(IUnknown)) return CLASS_E_NOAGGREGATION;   // COM aggregation rule
        EcoarApo* apo = new (std::nothrow) EcoarApo(outer, m_isMfx);
        if (!apo) return E_OUTOFMEMORY;
        HRESULT hr = apo->NDQueryInterface(riid, ppv);
        apo->NDRelease();
        return hr;
    }
    STDMETHODIMP LockServer(BOOL lock) override {
        if (lock) InterlockedIncrement(&g_locks); else InterlockedDecrement(&g_locks);
        return S_OK;
    }

private:
    const bool m_isMfx;
};
static Factory g_sfxFactory(false);
static Factory g_mfxFactory(true);

static LONG SetStr(HKEY k, const wchar_t* name, const wchar_t* v) {
    return RegSetValueExW(k, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(v), static_cast<DWORD>((wcslen(v) + 1) * sizeof(wchar_t)));
}
static LONG SetDw(HKEY k, const wchar_t* name, DWORD v) {
    return RegSetValueExW(k, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&v), sizeof(v));
}

static HRESULT RegisterClass(const CLSID& clsid, const wchar_t* friendly) {
    wchar_t id[64], iid[64], path[MAX_PATH], key[256];
    StringFromGUID2(clsid, id, 64);
    StringFromGUID2(__uuidof(IAudioProcessingObject), iid, 64);
    if (!GetModuleFileNameW(g_module, path, MAX_PATH)) return HRESULT_FROM_WIN32(GetLastError());

    HKEY k;
    swprintf_s(key, L"SOFTWARE\\Classes\\CLSID\\%s", id);
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, key, 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr)) return SELFREG_E_CLASS;
    SetStr(k, nullptr, friendly);
    RegCloseKey(k);
    swprintf_s(key, L"SOFTWARE\\Classes\\CLSID\\%s\\InprocServer32", id);
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, key, 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr)) return SELFREG_E_CLASS;
    SetStr(k, nullptr, path);
    SetStr(k, L"ThreadingModel", L"Both");
    RegCloseKey(k);

    swprintf_s(key, L"SOFTWARE\\Classes\\AudioEngine\\AudioProcessingObjects\\%s", id);
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, key, 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr)) return SELFREG_E_CLASS;
    SetStr(k, L"FriendlyName", friendly);
    SetStr(k, L"Copyright", kCopyright);
    SetDw(k, L"MajorVersion", 1);
    SetDw(k, L"MinorVersion", 0);
    SetDw(k, L"Flags", APO_FLAG_DEFAULT);
    SetDw(k, L"MinInputConnections", 1);
    SetDw(k, L"MaxInputConnections", 1);
    SetDw(k, L"MinOutputConnections", 1);
    SetDw(k, L"MaxOutputConnections", 1);
    SetDw(k, L"MaxInstances", 0xFFFFFFFF);
    SetDw(k, L"NumAPOInterfaces", 1);
    SetStr(k, L"APOInterface0", iid);
    RegCloseKey(k);
    return S_OK;
}

static void UnregisterClass(const CLSID& clsid) {
    wchar_t id[64], key[256];
    StringFromGUID2(clsid, id, 64);
    swprintf_s(key, L"SOFTWARE\\Classes\\AudioEngine\\AudioProcessingObjects\\%s", id);
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, key);
    swprintf_s(key, L"SOFTWARE\\Classes\\CLSID\\%s", id);
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, key);
}

STDAPI DllRegisterServer() {
    HRESULT hr = RegisterClass(CLSID_EcoarSfx, L"Ecoar Mic Mixer");
    return FAILED(hr) ? hr : RegisterClass(CLSID_EcoarMfx, L"Ecoar Mic Mixer (RAW)");
}

STDAPI DllUnregisterServer() {
    UnregisterClass(CLSID_EcoarSfx);
    UnregisterClass(CLSID_EcoarMfx);
    return S_OK;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (rclsid == CLSID_EcoarSfx) return g_sfxFactory.QueryInterface(riid, ppv);
    if (rclsid == CLSID_EcoarMfx) return g_mfxFactory.QueryInterface(riid, ppv);
    return CLASS_E_CLASSNOTAVAILABLE;
}

STDAPI DllCanUnloadNow() { return (g_objects == 0 && g_locks == 0) ? S_OK : S_FALSE; }

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) { g_module = h; DisableThreadLibraryCalls(h); }
    return TRUE;
}
