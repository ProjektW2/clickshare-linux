/*
 * csdup.dll - adds IDXGIOutput1::DuplicateOutput / IDXGIOutput5::DuplicateOutput1
 * to Wine's dxgi (which only has stubs) so that the ClickShare app can capture
 * the desktop. Frames come from a shared-memory file published by a Linux capture
 * helper when present, otherwise from GDI BitBlt, and are uploaded into a D3D11
 * texture on the caller's device.
 *
 * The DLL patches the (shared) IDXGIOutput vtable of Wine's dxgi when loaded.
 */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <initguid.h>
#include <d3d11.h>
#include <dxgi1_5.h>
#include <stdio.h>

static HRESULT (STDMETHODCALLTYPE *orig_output_GetDesc)(IDXGIOutput1 *, DXGI_OUTPUT_DESC *);

static void logmsg(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    OutputDebugStringA(buf);
    FILE *f = fopen("C:\\csdup.log", "a");
    if (f) { fputs(buf, f); fputc('\n', f); fclose(f); }
}

static BOOL trace;

/* Rate logging is on while C:\csdup.trace exists; the launcher creates or removes it. */
static BOOL trace_enabled(void)
{
    return GetFileAttributesW(L"C:\\csdup.trace") != INVALID_FILE_ATTRIBUTES;
}

/* ---------------------------------------------------------------- */

#define SHM_HEADER_SIZE 4096
#define SHM_MAX_DIM 8192

typedef struct shm_header
{
    char magic[8];
    UINT32 width, height, stride, generation, seq, reserved;
    UINT64 timestamp_ns;
} shm_header;

enum source { SOURCE_GDI, SOURCE_SHM };

typedef struct dup
{
    IDXGIOutputDuplication iface;
    LONG ref;
    enum source source;
    struct
    {
        HANDLE file, mapping;
        const BYTE *view;
        UINT32 stride, generation, seq;
    } shm;
    IDXGIOutput1 *output;
    ID3D11Device *device;
    ID3D11DeviceContext *context;
    ID3D11Texture2D *texture;
    RECT rect;
    int width, height;
    HDC screen_dc, mem_dc;
    HBITMAP dib;
    void *bits;
    LARGE_INTEGER last, freq;
    struct { LARGE_INTEGER start; UINT frames, timeouts; } stats;
    BOOL frame_held;
} dup;

static inline dup *impl(IDXGIOutputDuplication *iface)
{
    return CONTAINING_RECORD(iface, dup, iface);
}

static HRESULT STDMETHODCALLTYPE d_QueryInterface(IDXGIOutputDuplication *iface, REFIID riid, void **out)
{
    if (IsEqualGUID(riid, &IID_IUnknown) || IsEqualGUID(riid, &IID_IDXGIObject)
            || IsEqualGUID(riid, &IID_IDXGIOutputDuplication))
    {
        IDXGIOutputDuplication_AddRef(iface);
        *out = iface;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE d_AddRef(IDXGIOutputDuplication *iface)
{
    return InterlockedIncrement(&impl(iface)->ref);
}

static ULONG STDMETHODCALLTYPE d_Release(IDXGIOutputDuplication *iface)
{
    dup *d = impl(iface);
    ULONG ref = InterlockedDecrement(&d->ref);
    if (!ref)
    {
        if (d->texture) ID3D11Texture2D_Release(d->texture);
        if (d->context) ID3D11DeviceContext_Release(d->context);
        if (d->device) ID3D11Device_Release(d->device);
        if (d->output) IDXGIOutput1_Release(d->output);
        switch (d->source)
        {
        case SOURCE_GDI:
            if (d->dib) DeleteObject(d->dib);
            if (d->mem_dc) DeleteDC(d->mem_dc);
            if (d->screen_dc) ReleaseDC(NULL, d->screen_dc);
            break;
        case SOURCE_SHM:
            UnmapViewOfFile(d->shm.view);
            CloseHandle(d->shm.mapping);
            CloseHandle(d->shm.file);
            break;
        }
        HeapFree(GetProcessHeap(), 0, d);
        logmsg("csdup: duplication released");
    }
    return ref;
}

static HRESULT STDMETHODCALLTYPE d_SetPrivateData(IDXGIOutputDuplication *iface, REFGUID g, UINT s, const void *p)
{ return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE d_SetPrivateDataInterface(IDXGIOutputDuplication *iface, REFGUID g, const IUnknown *p)
{ return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE d_GetPrivateData(IDXGIOutputDuplication *iface, REFGUID g, UINT *s, void *p)
{ return E_NOTIMPL; }

static HRESULT STDMETHODCALLTYPE d_GetParent(IDXGIOutputDuplication *iface, REFIID riid, void **parent)
{
    return IDXGIOutput1_QueryInterface(impl(iface)->output, riid, parent);
}

static void STDMETHODCALLTYPE d_GetDesc(IDXGIOutputDuplication *iface, DXGI_OUTDUPL_DESC *desc)
{
    dup *d = impl(iface);
    memset(desc, 0, sizeof(*desc));
    desc->ModeDesc.Width = d->width;
    desc->ModeDesc.Height = d->height;
    desc->ModeDesc.RefreshRate.Numerator = 60;
    desc->ModeDesc.RefreshRate.Denominator = 1;
    desc->ModeDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc->Rotation = DXGI_MODE_ROTATION_IDENTITY;
    desc->DesktopImageInSystemMemory = FALSE;
}

static void gdi_grab(dup *d)
{
    CURSORINFO ci = { sizeof(ci) };

    BitBlt(d->mem_dc, 0, 0, d->width, d->height, d->screen_dc, d->rect.left, d->rect.top, SRCCOPY | CAPTUREBLT);
    if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING))
    {
        ICONINFO ii;
        if (GetIconInfo(ci.hCursor, &ii))
        {
            DrawIconEx(d->mem_dc, ci.ptScreenPos.x - d->rect.left - (int)ii.xHotspot,
                    ci.ptScreenPos.y - d->rect.top - (int)ii.yHotspot, ci.hCursor, 0, 0, 0, NULL, DI_NORMAL);
            if (ii.hbmMask) DeleteObject(ii.hbmMask);
            if (ii.hbmColor) DeleteObject(ii.hbmColor);
        }
    }
    GdiFlush();
    /* GDI leaves alpha at 0; make the image opaque. */
    {
        DWORD *p = d->bits, *end = p + d->width * d->height;
        for (; p < end; ++p) *p |= 0xff000000;
    }
    ID3D11DeviceContext_UpdateSubresource(d->context, (ID3D11Resource *)d->texture, 0, NULL,
            d->bits, d->width * 4, 0);
}

static HRESULT shm_grab(dup *d, UINT timeout)
{
    const volatile shm_header *h = (const volatile shm_header *)d->shm.view;
    const DWORD start = GetTickCount();
    UINT32 seq, now;
    int attempt;

    for (;;)
    {
        if (h->generation != d->shm.generation) return DXGI_ERROR_ACCESS_LOST;
        seq = h->seq;
        if (seq && seq != d->shm.seq) break;
        if (GetTickCount() - start >= timeout) return DXGI_ERROR_WAIT_TIMEOUT;
        Sleep(1);
    }
    for (attempt = 0; attempt < 2; ++attempt)
    {
        ID3D11DeviceContext_UpdateSubresource(d->context, (ID3D11Resource *)d->texture, 0, NULL,
                d->shm.view + SHM_HEADER_SIZE + (SIZE_T)(seq % 2) * d->shm.stride * d->height,
                d->shm.stride, 0);
        MemoryBarrier();
        if (h->generation != d->shm.generation) return DXGI_ERROR_ACCESS_LOST;
        now = h->seq;
        if (now - seq < 2) break;
        seq = now;
    }
    d->shm.seq = seq;
    return S_OK;
}

static HRESULT acquire_next_frame(dup *d, UINT timeout, DXGI_OUTDUPL_FRAME_INFO *info,
        IDXGIResource **resource)
{
    const LONGLONG interval = d->freq.QuadPart / 30; /* ~30 fps */
    LARGE_INTEGER now;
    LONGLONG wait_ms;
    HRESULT hr;

    switch (d->source)
    {
    case SOURCE_GDI:
        QueryPerformanceCounter(&now);
        wait_ms = (d->last.QuadPart + interval - now.QuadPart) * 1000 / d->freq.QuadPart;
        if (wait_ms > 0)
        {
            if ((UINT)wait_ms > timeout)
            {
                Sleep(timeout);
                return DXGI_ERROR_WAIT_TIMEOUT;
            }
            Sleep((DWORD)wait_ms);
            QueryPerformanceCounter(&now);
        }
        d->last = now;
        gdi_grab(d);
        break;
    case SOURCE_SHM:
        if (FAILED(hr = shm_grab(d, timeout))) return hr;
        QueryPerformanceCounter(&now);
        break;
    }

    memset(info, 0, sizeof(*info));
    info->LastPresentTime = now;
    info->AccumulatedFrames = 1;
    info->TotalMetadataBufferSize = sizeof(RECT);
    info->PointerPosition.Visible = FALSE;

    d->frame_held = TRUE;
    return ID3D11Texture2D_QueryInterface(d->texture, &IID_IDXGIResource, (void **)resource);
}

static HRESULT STDMETHODCALLTYPE d_AcquireNextFrame(IDXGIOutputDuplication *iface, UINT timeout,
        DXGI_OUTDUPL_FRAME_INFO *info, IDXGIResource **resource)
{
    dup *d = impl(iface);
    HRESULT hr = acquire_next_frame(d, timeout, info, resource);
    LARGE_INTEGER now;

    if (!trace) return hr;
    QueryPerformanceCounter(&now);
    if (!d->stats.start.QuadPart) d->stats.start = now;
    if (hr == S_OK) d->stats.frames++;
    else if (hr == DXGI_ERROR_WAIT_TIMEOUT) d->stats.timeouts++;
    if (now.QuadPart - d->stats.start.QuadPart >= 5 * d->freq.QuadPart)
    {
        double secs = (double)(now.QuadPart - d->stats.start.QuadPart) / d->freq.QuadPart;
        logmsg("csdup: %.1f fps acquired, %u timeouts (timeout %u ms) over %.1fs",
                d->stats.frames / secs, d->stats.timeouts, timeout, secs);
        d->stats.start = now;
        d->stats.frames = d->stats.timeouts = 0;
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE d_GetFrameDirtyRects(IDXGIOutputDuplication *iface, UINT size,
        RECT *rects, UINT *required)
{
    dup *d = impl(iface);
    *required = sizeof(RECT);
    if (size < sizeof(RECT)) return DXGI_ERROR_MORE_DATA;
    SetRect(rects, 0, 0, d->width, d->height);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE d_GetFrameMoveRects(IDXGIOutputDuplication *iface, UINT size,
        DXGI_OUTDUPL_MOVE_RECT *rects, UINT *required)
{
    *required = 0;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE d_GetFramePointerShape(IDXGIOutputDuplication *iface, UINT size,
        void *buffer, UINT *required, DXGI_OUTDUPL_POINTER_SHAPE_INFO *info)
{
    *required = 0;
    if (info) memset(info, 0, sizeof(*info));
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE d_MapDesktopSurface(IDXGIOutputDuplication *iface, DXGI_MAPPED_RECT *rect)
{ return DXGI_ERROR_UNSUPPORTED; }
static HRESULT STDMETHODCALLTYPE d_UnMapDesktopSurface(IDXGIOutputDuplication *iface)
{ return DXGI_ERROR_INVALID_CALL; }

static HRESULT STDMETHODCALLTYPE d_ReleaseFrame(IDXGIOutputDuplication *iface)
{
    impl(iface)->frame_held = FALSE;
    return S_OK;
}

static IDXGIOutputDuplicationVtbl dup_vtbl =
{
    d_QueryInterface, d_AddRef, d_Release,
    d_SetPrivateData, d_SetPrivateDataInterface, d_GetPrivateData, d_GetParent,
    d_GetDesc, d_AcquireNextFrame, d_GetFrameDirtyRects, d_GetFrameMoveRects,
    d_GetFramePointerShape, d_MapDesktopSurface, d_UnMapDesktopSurface, d_ReleaseFrame,
};

static DWORD open_shm(dup *d)
{
    WCHAR path[MAX_PATH] = L"Z:";
    DWORD len = GetEnvironmentVariableW(L"CSDUP_CAPTURE", path + 2, MAX_PATH - 2), err = 0, i;
    LARGE_INTEGER size;
    shm_header h;
    const void *view;
    ULONGLONG need;

    if (!len || len >= MAX_PATH - 2) lstrcpyW(path, L"Z:\\dev\\shm\\clickshare-capture");
    for (i = 0; path[i]; ++i) if (path[i] == '/') path[i] = '\\';

    d->shm.file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            NULL, OPEN_EXISTING, 0, NULL);
    if (d->shm.file == INVALID_HANDLE_VALUE)
    {
        d->shm.file = NULL;
        return GetLastError();
    }
    if (!GetFileSizeEx(d->shm.file, &size)) { err = GetLastError(); goto fail; }
    if (size.QuadPart < SHM_HEADER_SIZE) { err = ERROR_INVALID_DATA; goto fail; }
    if (!(d->shm.mapping = CreateFileMappingW(d->shm.file, NULL, PAGE_READONLY, 0, 0, NULL)))
    { err = GetLastError(); goto fail; }
    if (!(view = MapViewOfFile(d->shm.mapping, FILE_MAP_READ, 0, 0, sizeof(h)))) { err = GetLastError(); goto fail; }
    memcpy(&h, view, sizeof(h));
    UnmapViewOfFile(view);

    need = SHM_HEADER_SIZE + 2ull * h.stride * h.height;
    if (memcmp(h.magic, "CSDUP001", 8) || !h.width || h.width > SHM_MAX_DIM || !h.height || h.height > SHM_MAX_DIM
            || h.stride < h.width * 4 || need > (ULONGLONG)size.QuadPart || need > (SIZE_T)-1)
    { err = ERROR_INVALID_DATA; goto fail; }
    if (!(d->shm.view = MapViewOfFile(d->shm.mapping, FILE_MAP_READ, 0, 0, (SIZE_T)need)))
    { err = GetLastError(); goto fail; }

    d->width = h.width;
    d->height = h.height;
    d->shm.stride = h.stride;
    d->shm.generation = h.generation;
    logmsg("csdup: shm source %ux%u stride %u gen %u", h.width, h.height, h.stride, h.generation);
    return 0;

fail:
    if (d->shm.mapping) CloseHandle(d->shm.mapping);
    CloseHandle(d->shm.file);
    d->shm.mapping = d->shm.file = NULL;
    return err;
}

static HRESULT create_dup(IDXGIOutput1 *output, IUnknown *device, IDXGIOutputDuplication **out)
{
    DWORD err;
    DXGI_OUTPUT_DESC odesc;
    D3D11_TEXTURE2D_DESC tdesc = {0};
    BITMAPINFO bmi = {0};
    HRESULT hr;
    dup *d;

    *out = NULL;
    if (!device) return E_INVALIDARG;
    if (FAILED(hr = orig_output_GetDesc(output, &odesc))) return hr;

    d = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*d));
    d->iface.lpVtbl = &dup_vtbl;
    d->ref = 1;
    d->rect = odesc.DesktopCoordinates;
    d->width = d->rect.right - d->rect.left;
    d->height = d->rect.bottom - d->rect.top;
    IDXGIOutput1_AddRef(output);
    d->output = output;
    QueryPerformanceFrequency(&d->freq);

    if (FAILED(hr = IUnknown_QueryInterface(device, &IID_ID3D11Device, (void **)&d->device)))
    {
        logmsg("csdup: device is not a D3D11 device (hr %#lx)", hr);
        d_Release(&d->iface);
        return hr;
    }
    ID3D11Device_GetImmediateContext(d->device, &d->context);

    if ((err = open_shm(d)))
        logmsg("csdup: no shm source (err %lu), using GDI", err);
    else
        d->source = SOURCE_SHM;

    tdesc.Width = d->width;
    tdesc.Height = d->height;
    tdesc.MipLevels = 1;
    tdesc.ArraySize = 1;
    tdesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    tdesc.SampleDesc.Count = 1;
    tdesc.Usage = D3D11_USAGE_DEFAULT;
    tdesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    if (FAILED(hr = ID3D11Device_CreateTexture2D(d->device, &tdesc, NULL, &d->texture)))
    {
        logmsg("csdup: CreateTexture2D failed (hr %#lx)", hr);
        d_Release(&d->iface);
        return hr;
    }

    if (d->source == SOURCE_GDI)
    {
        d->screen_dc = GetDC(NULL);
        d->mem_dc = CreateCompatibleDC(d->screen_dc);
        bmi.bmiHeader.biSize = sizeof(bmi.bmiHeader);
        bmi.bmiHeader.biWidth = d->width;
        bmi.bmiHeader.biHeight = -d->height; /* top-down */
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        d->dib = CreateDIBSection(d->mem_dc, &bmi, DIB_RGB_COLORS, &d->bits, NULL, 0);
        SelectObject(d->mem_dc, d->dib);
    }

    logmsg("csdup: duplication created %dx%d at %ld,%ld", d->width, d->height, d->rect.left, d->rect.top);
    *out = &d->iface;
    return S_OK;
}

/* ---------------------------------------------------------------- */

static HRESULT STDMETHODCALLTYPE hook_DuplicateOutput(IDXGIOutput1 *iface, IUnknown *device,
        IDXGIOutputDuplication **dup)
{
    logmsg("csdup: DuplicateOutput called");
    return create_dup(iface, device, dup);
}

static HRESULT STDMETHODCALLTYPE hook_DuplicateOutput1(IDXGIOutput5 *iface, IUnknown *device, UINT flags,
        UINT format_count, const DXGI_FORMAT *formats, IDXGIOutputDuplication **dup)
{
    logmsg("csdup: DuplicateOutput1 called");
    return create_dup((IDXGIOutput1 *)iface, device, dup);
}

static void patch(void **slot, void *fn)
{
    DWORD old;
    VirtualProtect(slot, sizeof(void *), PAGE_EXECUTE_READWRITE, &old);
    *slot = fn;
    VirtualProtect(slot, sizeof(void *), old, &old);
}

/* ---------------------------------------------------------------- */

/*
 * The app delay-loads its imports. A function that Wine's DLL does not export
 * makes the delay-load helper raise 0xC06D007F, which nothing handles, so the
 * app dies. Wine's user32 has no touch injection, which the app sets up when
 * it connects to a room. Resolving those import slots here keeps the helper
 * from ever running for them.
 */
static BOOL WINAPI stub_InitializeTouchInjection(UINT32 max_count, DWORD mode)
{
    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

static BOOL WINAPI stub_InjectTouchInput(UINT32 count, const void *contacts)
{
    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return FALSE;
}

static const struct { const char *dll, *name; void *stub; } missing_imports[] =
{
    { "user32.dll", "InitializeTouchInjection", stub_InitializeTouchInjection },
    { "user32.dll", "InjectTouchInput", stub_InjectTouchInput },
};

typedef struct delay_descriptor
{
    DWORD attributes, dll_name, module, iat, name_table, bound_iat, unload_iat, timestamp;
} delay_descriptor;

static void stub_missing_imports(void)
{
    BYTE *base = (BYTE *)GetModuleHandleW(NULL);
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY *dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
    delay_descriptor *desc;
    unsigned int i;

    if (!dir->VirtualAddress) return;
    for (desc = (delay_descriptor *)(base + dir->VirtualAddress); desc->dll_name; ++desc)
    {
        const char *dll;
        IMAGE_THUNK_DATA *names;
        void **slots;
        HMODULE module;

        /* Without this flag the fields are addresses, as only pre-2000 linkers wrote them. */
        if (!(desc->attributes & 1)) continue;
        dll = (const char *)(base + desc->dll_name);
        names = (IMAGE_THUNK_DATA *)(base + desc->name_table);
        slots = (void **)(base + desc->iat);
        /* Loading a DLL here could change what the app sees; one not loaded yet is left alone. */
        if (!(module = GetModuleHandleA(dll))) continue;
        for (; names->u1.AddressOfData; ++names, ++slots)
        {
            const char *name;

            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            name = (const char *)((IMAGE_IMPORT_BY_NAME *)(base + names->u1.AddressOfData))->Name;
            for (i = 0; i < ARRAYSIZE(missing_imports); ++i)
            {
                if (lstrcmpiA(dll, missing_imports[i].dll) || strcmp(name, missing_imports[i].name)) continue;
                if (GetProcAddress(module, name)) continue;
                patch(slots, missing_imports[i].stub);
                logmsg("csdup: %s has no %s, stubbed", dll, name);
            }
        }
    }
}

static DWORD WINAPI install(void *arg)
{
    IDXGIFactory1 *factory;
    IDXGIAdapter1 *adapter;
    IDXGIOutput *output;
    IDXGIOutput1 *output1;
    IDXGIOutput5 *output5;
    HRESULT hr;

    stub_missing_imports();
    if (FAILED(hr = CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&factory)))
    {
        logmsg("csdup: CreateDXGIFactory1 failed %#lx", hr);
        return 1;
    }
    if (FAILED(hr = IDXGIFactory1_EnumAdapters1(factory, 0, &adapter)))
    {
        logmsg("csdup: EnumAdapters1 failed %#lx", hr);
        IDXGIFactory1_Release(factory);
        return 1;
    }
    if (FAILED(hr = IDXGIAdapter1_EnumOutputs(adapter, 0, &output)))
    {
        logmsg("csdup: EnumOutputs failed %#lx", hr);
        IDXGIAdapter1_Release(adapter);
        IDXGIFactory1_Release(factory);
        return 1;
    }
    if (SUCCEEDED(IDXGIOutput_QueryInterface(output, &IID_IDXGIOutput1, (void **)&output1)))
    {
        orig_output_GetDesc = output1->lpVtbl->GetDesc;
        patch((void **)&output1->lpVtbl->DuplicateOutput, hook_DuplicateOutput);
        IDXGIOutput1_Release(output1);
        logmsg("csdup: patched DuplicateOutput");
    }
    if (SUCCEEDED(IDXGIOutput_QueryInterface(output, &IID_IDXGIOutput5, (void **)&output5)))
    {
        patch((void **)&output5->lpVtbl->DuplicateOutput1, hook_DuplicateOutput1);
        IDXGIOutput5_Release(output5);
        logmsg("csdup: patched DuplicateOutput1");
    }
    IDXGIOutput_Release(output);
    IDXGIAdapter1_Release(adapter);
    IDXGIFactory1_Release(factory);
    return 0;
}

/* draal adds this DLL to the app's import table with Detours, which requires an export at ordinal 1. */
__declspec(dllexport) BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, void *reserved)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        HANDLE t;
        DisableThreadLibraryCalls(inst);
        trace = trace_enabled();
        /* Pin ourselves: the vtable will point into this module. */
        {
            HMODULE self;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                    (LPCWSTR)DllMain, &self);
        }
        if ((t = CreateThread(NULL, 0, install, NULL, 0, NULL))) CloseHandle(t);
    }
    return TRUE;
}
