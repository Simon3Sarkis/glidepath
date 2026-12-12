// Glidepath - bench.cpp - GLIDEPATH 0.6.9: [Benchmark] Summary / FrameDumpSeconds - the record of a whole session.
// (The [Benchmark] Key / Seconds timed run lives in pacing.cpp; this module is the always-on, whole-session record.)
//
// The stutter work compares runs of the same route under different settings. Instead of a person reading an
// overlay, this module keeps every frame time of the session and writes, when the game exits:
//
//   <game folder>\glidepath_bench.txt    the summary: frames, average, 1% / 0.1% lows, hitch counts (>= 25 / 50 / 100 ms),
//                                        the worst 30 frames with their times, and the same per minute
//   <game folder>\glidepath_frames.csv   every frame: "t_ms,frame_ms" (t = the hitch log's clock), with the wall-clock
//                                        time of t = 0 in the header, so a replay window marked by another tool
//                                        (GpBench's MARK lines) can be cut out of it offline
//
// [Benchmark] FrameDumpSeconds = N also saves a small PNG of the frame every N seconds into <game folder>\glidepath_frames\
// (the back buffer, copied on the GPU through a copy queue that first waits for the game's direct queue, then
// scaled down to FrameDumpWidth pixels wide and encoded with WIC on a worker thread). Each dump's mean brightness
// and share of near-white pixels go to the log ("DUMP ..."), so a lighting glitch shows up as a jump between
// consecutive dumps without anyone watching the screen. HDR swap chains (RGB10A2, RGBA16F) are tone-clamped.
//
//   [Benchmark]
//   Summary = 0 | 1          write glidepath_bench.txt and glidepath_frames.csv at exit
//   FrameDumpSeconds = 0     0 = off; N = one PNG every N seconds
//   FrameDumpWidth = 960     width of the saved PNGs (the height follows the aspect ratio)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wincodec.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <algorithm>
#include <vector>
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

typedef void (*PFN_Log)(const char*, ...);
static PFN_Log s_log = NULL;
static bool s_summary = false;
static int  s_dumpSec = 0, s_dumpWidth = 960;
static char s_dir[MAX_PATH] = "";
static LONGLONG s_qpf = 1;
LONGLONG GpQpc0();   // glidepath.cpp: the hitch log's clock origin

// ---- frames -------------------------------------------------------------------------------------------------------
struct Frame { float at, ms; };   // at = seconds on the hitch log's clock
static std::vector<Frame> s_frames;   // presenting thread only, until exit
static CRITICAL_SECTION s_cs;
static FILETIME s_wall0 = {};         // wall clock at the first frame
static double   s_at0 = 0;            // its t on the hitch log's clock
static volatile LONG s_written = 0;

void BenchInit(const char* ini, PFN_Log log)
{
    s_log = log;
    s_summary = GetPrivateProfileIntA("Benchmark", "Summary", 0, ini) != 0;
    s_dumpSec = GetPrivateProfileIntA("Benchmark", "FrameDumpSeconds", 0, ini);
    s_dumpWidth = GetPrivateProfileIntA("Benchmark", "FrameDumpWidth", 960, ini);
    if (s_dumpWidth < 160) s_dumpWidth = 160;
    if (s_dumpSec < 0) s_dumpSec = 0;
    if (!s_summary && !s_dumpSec) return;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_qpf = f.QuadPart;
    InitializeCriticalSection(&s_cs);
    strncpy_s(s_dir, sizeof(s_dir), ini, _TRUNCATE);
    char* sl = strrchr(s_dir, '\\'); if (sl) sl[1] = 0; else s_dir[0] = 0;
    if (s_summary) s_frames.reserve(1 << 18);
    if (s_dumpSec)
    {
        char d[MAX_PATH]; _snprintf_s(d, sizeof(d), _TRUNCATE, "%sglidepath_frames", s_dir);
        CreateDirectoryA(d, NULL);
        // start clean: the previous run's images
        char pat[MAX_PATH]; _snprintf_s(pat, sizeof(pat), _TRUNCATE, "%s\\*.png", d);
        WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(pat, &fd);
        if (h != INVALID_HANDLE_VALUE)
        {
            do { char p[MAX_PATH]; _snprintf_s(p, sizeof(p), _TRUNCATE, "%s\\%s", d, fd.cFileName); DeleteFileA(p); } while (FindNextFileA(h, &fd));
            FindClose(h);
        }
    }
    s_log("bench: summary %s, frame dumps %s", s_summary ? "on (glidepath_bench.txt, glidepath_frames.csv at exit)" : "off",
          s_dumpSec ? "on" : "off");
}

void BenchFrame(double ms, double atMs)
{
    if (!s_summary || s_written) return;
    EnterCriticalSection(&s_cs);   // BenchExit may run on another thread (process exit) while this one still presents
    if (s_written) { LeaveCriticalSection(&s_cs); return; }
    if (s_frames.empty()) { GetSystemTimeAsFileTime(&s_wall0); s_at0 = atMs; }
    if (s_frames.size() < (1u << 22)) { Frame f = { (float)(atMs / 1000.0), (float)ms }; s_frames.push_back(f); }
    LeaveCriticalSection(&s_cs);
}

static void WallText(const FILETIME& ft, char* out, size_t n)
{
    SYSTEMTIME utc, loc; FileTimeToSystemTime(&ft, &utc); SystemTimeToTzSpecificLocalTime(NULL, &utc, &loc);
    _snprintf_s(out, n, _TRUNCATE, "%04d-%02d-%02d %02d:%02d:%02d.%03d", loc.wYear, loc.wMonth, loc.wDay, loc.wHour, loc.wMinute, loc.wSecond, loc.wMilliseconds);
}

// avg / lows / hitch counts of a range of frames
struct Agg { int n; double sec, avg, worst, worstAt, low1, low01; int h25, h50, h100; };
static Agg Aggregate(const Frame* f, int n)
{
    Agg a = {}; a.n = n; if (!n) return a;
    std::vector<float> ms(n);
    for (int i = 0; i < n; ++i)
    {
        ms[i] = f[i].ms; a.sec += f[i].ms / 1000.0;
        if (f[i].ms > a.worst) { a.worst = f[i].ms; a.worstAt = f[i].at; }
        if (f[i].ms >= 25) ++a.h25; if (f[i].ms >= 50) ++a.h50; if (f[i].ms >= 100) ++a.h100;
    }
    a.avg = a.sec * 1000.0 / n;
    std::sort(ms.begin(), ms.end());
    int n1 = n / 100 > 0 ? n / 100 : 1, n01 = n / 1000 > 0 ? n / 1000 : 1;
    double s1 = 0, s01 = 0;
    for (int i = 0; i < n1; ++i) s1 += ms[n - 1 - i];
    for (int i = 0; i < n01; ++i) s01 += ms[n - 1 - i];
    a.low1 = s1 / n1; a.low01 = s01 / n01;   // the average frame time of the slowest 1% / 0.1% (CapFrameX's definition)
    return a;
}
static void AggLine(FILE* f, const char* label, const Agg& a)
{
    if (!a.n) { fprintf(f, "%-14s no frames\r\n", label); return; }
    fprintf(f, "%-14s %7d frames %7.1f s | avg %6.2f ms (%6.1f fps) | 1%% low %6.1f fps (%.1f ms) | 0.1%% low %6.1f fps (%.1f ms) | worst %6.1f ms at %7.1f s | >=25 ms %4d, >=50 ms %3d, >=100 ms %3d\r\n",
            label, a.n, a.sec, a.avg, a.avg > 0 ? 1000.0 / a.avg : 0, a.low1 > 0 ? 1000.0 / a.low1 : 0, a.low1, a.low01 > 0 ? 1000.0 / a.low01 : 0, a.low01,
            a.worst, a.worstAt, a.h25, a.h50, a.h100);
}

void BenchExit()
{
    if (!s_summary) return;
    EnterCriticalSection(&s_cs);   // waits for a frame being added right now; no frame is added after this
    LONG was = InterlockedExchange(&s_written, 1);
    LeaveCriticalSection(&s_cs);
    if (was) return;
    const Frame* fr = s_frames.data(); int n = (int)s_frames.size();
    char wall[64]; WallText(s_wall0, wall, sizeof(wall));
    char p[MAX_PATH];
    _snprintf_s(p, sizeof(p), _TRUNCATE, "%sglidepath_frames.csv", s_dir);
    FILE* f = NULL;
    if (fopen_s(&f, p, "wb") == 0 && f)
    {
        fprintf(f, "# Glidepath frames: t_ms = the hitch log's clock; the first frame (t_ms %.1f) ended at wall clock %s local\r\n", s_at0, wall);
        fprintf(f, "t_ms,frame_ms\r\n");
        for (int i = 0; i < n; ++i) fprintf(f, "%.1f,%.2f\r\n", fr[i].at * 1000.0, fr[i].ms);
        fclose(f);
    }
    _snprintf_s(p, sizeof(p), _TRUNCATE, "%sglidepath_bench.txt", s_dir);
    if (fopen_s(&f, p, "wb") != 0 || !f) return;
    FILETIME now; GetSystemTimeAsFileTime(&now); char wallEnd[64]; WallText(now, wallEnd, sizeof(wallEnd));
    fprintf(f, "GLIDEPATH BENCH SUMMARY | first frame at %s (t = %.1f s), exit at %s | frame times from Present to Present\r\n\r\n", wall, s_at0 / 1000.0, wallEnd);
    AggLine(f, "whole session", Aggregate(fr, n));
    fprintf(f, "\r\nper minute (of the hitch log's clock):\r\n");
    int start = 0;
    while (start < n)
    {
        int minute = (int)(fr[start].at / 60.0);
        int end = start;
        while (end < n && (int)(fr[end].at / 60.0) == minute) ++end;
        char label[32]; _snprintf_s(label, sizeof(label), _TRUNCATE, "min %3d-%3d s", minute * 60, minute * 60 + 60);
        AggLine(f, label, Aggregate(fr + start, end - start));
        start = end;
    }
    // the worst 30 frames
    std::vector<int> idx(n); for (int i = 0; i < n; ++i) idx[i] = i;
    int top = n < 30 ? n : 30;
    std::partial_sort(idx.begin(), idx.begin() + top, idx.end(), [fr](int a, int b) { return fr[a].ms > fr[b].ms; });
    fprintf(f, "\r\nworst %d frames (t s: ms):", top);
    for (int i = 0; i < top; ++i) fprintf(f, "%s %.1f: %.1f", i ? "," : "", fr[idx[i]].at, fr[idx[i]].ms);
    fprintf(f, "\r\n");
    fclose(f);
    if (s_log) s_log("bench: %d frames written to glidepath_bench.txt / glidepath_frames.csv", n);
}

// ---- frame dumps --------------------------------------------------------------------------------------------------
static ID3D12CommandQueue* volatile s_directQ = NULL;   // the game's direct queue that last ran command lists
void BenchNoteDirectQueue(ID3D12CommandQueue* q) { s_directQ = q; }

static ID3D12Device* s_dev = NULL;
static ID3D12CommandQueue* s_copyQ = NULL;
static ID3D12CommandAllocator* s_alloc = NULL;
static ID3D12GraphicsCommandList* s_list = NULL;
static ID3D12Fence* s_fence = NULL;      // signalled by the direct queue, waited on by the copy queue
static ID3D12Fence* s_done = NULL;       // signalled by the copy queue when the copy is complete
static UINT64 s_fenceV = 0, s_doneV = 0;
static HANDLE s_doneEvt = NULL, s_workEvt = NULL;
static ID3D12Resource* s_readback = NULL;
static UINT64 s_readbackSize = 0;
static D3D12_PLACED_SUBRESOURCE_FOOTPRINT s_foot = {};
static UINT s_w = 0, s_h = 0; static DXGI_FORMAT s_fmt = DXGI_FORMAT_UNKNOWN;
static volatile LONG s_busy = 0;
static double s_lastDump = -1e9, s_dumpAt = 0;
static int s_dumpN = 0;
static bool s_dumpFailed = false;

static bool DumpSetup(ID3D12Resource* bb)
{
    if (s_dev)
    {
        // the game made a new device (settings change, device lost): our objects belong to the old one
        ID3D12Device* now = NULL;
        if (FAILED(bb->GetDevice(__uuidof(ID3D12Device), (void**)&now)) || !now) return false;
        bool same = now == s_dev; now->Release();
        return same;
    }
    if (FAILED(bb->GetDevice(__uuidof(ID3D12Device), (void**)&s_dev))) return false;
    D3D12_COMMAND_QUEUE_DESC qd = {}; qd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    if (FAILED(s_dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void**)&s_copyQ))) return false;
    if (FAILED(s_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, __uuidof(ID3D12CommandAllocator), (void**)&s_alloc))) return false;
    if (FAILED(s_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, s_alloc, NULL, __uuidof(ID3D12GraphicsCommandList), (void**)&s_list))) return false;
    s_list->Close();
    if (FAILED(s_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void**)&s_fence))) return false;
    if (FAILED(s_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void**)&s_done))) return false;
    s_doneEvt = CreateEventA(NULL, FALSE, FALSE, NULL);
    return true;
}
static bool DumpReadback(ID3D12Resource* bb)
{
    D3D12_RESOURCE_DESC d = bb->GetDesc();
    if (s_readback && d.Width == s_w && d.Height == s_h && d.Format == s_fmt) return true;
    if (s_readback) { s_readback->Release(); s_readback = NULL; }
    s_w = (UINT)d.Width; s_h = d.Height; s_fmt = d.Format;
    UINT64 total = 0;
    s_dev->GetCopyableFootprints(&d, 0, 1, 0, &s_foot, NULL, NULL, &total);
    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd = {}; rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = total; rd.Height = 1; rd.DepthOrArraySize = 1;
    rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(s_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, __uuidof(ID3D12Resource), (void**)&s_readback))) return false;
    s_readbackSize = total;
    return true;
}

// 8-bit BGR of one source pixel, by format
static inline float Half(unsigned short h)
{
    unsigned s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float v = e == 0 ? ldexpf((float)m, -24) : e == 31 ? 65504.f : ldexpf((float)(m + 1024), (int)e - 25);
    return s ? -v : v;
}
static inline void Pixel(const BYTE* p, DXGI_FORMAT fmt, float* r, float* g, float* b)
{
    switch (fmt)
    {
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        *b = p[0] / 255.f; *g = p[1] / 255.f; *r = p[2] / 255.f; break;
    case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    {   // HDR10 output: PQ encoded; the curve is kept as is (bright stays bright), only scaled to 8 bits
        unsigned v = *(const unsigned*)p;
        *r = (v & 1023) / 1023.f; *g = ((v >> 10) & 1023) / 1023.f; *b = ((v >> 20) & 1023) / 1023.f; break;
    }
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    {   // scRGB linear: 1.0 = SDR white; clamp and gamma
        const unsigned short* h = (const unsigned short*)p;
        float c[3] = { Half(h[0]), Half(h[1]), Half(h[2]) };
        for (int i = 0; i < 3; ++i) { if (c[i] < 0) c[i] = 0; if (c[i] > 1) c[i] = 1; c[i] = powf(c[i], 1.f / 2.2f); }
        *r = c[0]; *g = c[1]; *b = c[2]; break;
    }
    default:   // R8G8B8A8 and anything else 32-bit: assume RGBA
        *r = p[0] / 255.f; *g = p[1] / 255.f; *b = p[2] / 255.f; break;
    }
}
static int BytesPer(DXGI_FORMAT fmt) { return fmt == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4; }

static bool WritePng(const char* path, const BYTE* bgr, UINT w, UINT h)
{
    IWICImagingFactory* fac = NULL; IWICBitmapEncoder* enc = NULL; IWICBitmapFrameEncode* fr = NULL; IWICStream* st = NULL;
    bool ok = false;
    wchar_t wpath[MAX_PATH]; MultiByteToWideChar(CP_ACP, 0, path, -1, wpath, MAX_PATH);
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, __uuidof(IWICImagingFactory), (void**)&fac))) return false;
    do
    {
        if (FAILED(fac->CreateStream(&st)) || FAILED(st->InitializeFromFilename(wpath, GENERIC_WRITE))) break;
        if (FAILED(fac->CreateEncoder(GUID_ContainerFormatPng, NULL, &enc)) || FAILED(enc->Initialize(st, WICBitmapEncoderNoCache))) break;
        if (FAILED(enc->CreateNewFrame(&fr, NULL)) || FAILED(fr->Initialize(NULL))) break;
        WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
        if (FAILED(fr->SetSize(w, h)) || FAILED(fr->SetPixelFormat(&pf))) break;
        if (FAILED(fr->WritePixels(h, w * 3, w * 3 * h, (BYTE*)bgr))) break;
        if (FAILED(fr->Commit()) || FAILED(enc->Commit())) break;
        ok = true;
    } while (0);
    if (fr) fr->Release(); if (enc) enc->Release(); if (st) st->Release(); fac->Release();
    return ok;
}

static DWORD WINAPI DumpWorker(LPVOID)
{
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    std::vector<BYTE> out;
    for (;;)
    {
        WaitForSingleObject(s_workEvt, INFINITE);
        if (WaitForSingleObject(s_doneEvt, 3000) != WAIT_OBJECT_0) { s_log("DUMP: the copy did not finish in 3 s - frame dumps off"); s_dumpFailed = true; InterlockedExchange(&s_busy, 0); continue; }
        BYTE* src = NULL; D3D12_RANGE rg = { 0, (SIZE_T)s_readbackSize };
        if (SUCCEEDED(s_readback->Map(0, &rg, (void**)&src)) && src)
        {
            int f = (int)ceil(s_w / (double)s_dumpWidth); if (f < 1) f = 1;
            UINT ow = s_w / f, oh = s_h / f, bpp = BytesPer(s_fmt), pitch = s_foot.Footprint.RowPitch;
            out.resize((size_t)ow * oh * 3);
            double lumaSum = 0; UINT bright = 0;
            for (UINT y = 0; y < oh; ++y)
                for (UINT x = 0; x < ow; ++x)
                {
                    float r = 0, g = 0, b = 0;
                    for (int dy = 0; dy < f; ++dy)
                    {
                        const BYTE* row = src + s_foot.Offset + (size_t)(y * f + dy) * pitch + (size_t)x * f * bpp;
                        for (int dx = 0; dx < f; ++dx) { float pr, pg, pb; Pixel(row + dx * bpp, s_fmt, &pr, &pg, &pb); r += pr; g += pg; b += pb; }
                    }
                    float inv = 1.f / (f * f); r *= inv; g *= inv; b *= inv;
                    BYTE* o = &out[((size_t)y * ow + x) * 3];
                    o[0] = (BYTE)(b * 255.f + 0.5f); o[1] = (BYTE)(g * 255.f + 0.5f); o[2] = (BYTE)(r * 255.f + 0.5f);
                    float luma = 0.2126f * r + 0.7152f * g + 0.0722f * b;
                    lumaSum += luma; if (luma > 0.9f) ++bright;
                }
            D3D12_RANGE none = { 0, 0 }; s_readback->Unmap(0, &none);
            char path[MAX_PATH];
            _snprintf_s(path, sizeof(path), _TRUNCATE, "%sglidepath_frames\\f%04d_%07.1fs.png", s_dir, s_dumpN, s_dumpAt);
            bool ok = WritePng(path, out.data(), ow, oh);
            s_log("DUMP %d at %.1f s: %s | %ux%u from %ux%u | mean brightness %.1f%%, near-white %.2f%%%s", s_dumpN, s_dumpAt,
                  strrchr(path, '\\') + 1, ow, oh, s_w, s_h, 100.0 * lumaSum / (ow * oh), 100.0 * bright / (ow * oh), ok ? "" : " | PNG write FAILED");
        }
        InterlockedExchange(&s_busy, 0);
    }
}

// Called on the presenting thread just before the game's Present: the frame about to be shown is in the current back buffer.
void BenchPresent(IDXGISwapChain* sc)
{
    if (!s_dumpSec || s_dumpFailed) return;
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    double now = (double)(q.QuadPart - GpQpc0()) / s_qpf;
    if (now - s_lastDump < s_dumpSec) return;
    if (InterlockedCompareExchange(&s_busy, 1, 0)) return;
    s_lastDump = now;
    // the swap chain's own queue (a D3D12 swap chain's "device" is its queue): the frame is finished there;
    // the last direct queue seen is only the fallback
    ID3D12CommandQueue* dq = NULL;
    if (FAILED(sc->GetDevice(__uuidof(ID3D12CommandQueue), (void**)&dq)) || !dq) { dq = s_directQ; if (dq) dq->AddRef(); }
    IDXGISwapChain3* sc3 = NULL; ID3D12Resource* bb = NULL;
    bool ok = false;
    do
    {
        if (!dq) break;
        if (FAILED(sc->QueryInterface(__uuidof(IDXGISwapChain3), (void**)&sc3))) break;
        if (FAILED(sc->GetBuffer(sc3->GetCurrentBackBufferIndex(), __uuidof(ID3D12Resource), (void**)&bb))) break;
        if (!DumpSetup(bb) || !DumpReadback(bb)) { s_dumpFailed = true; s_log("DUMP: Direct3D 12 setup failed - frame dumps off"); break; }
        if (!s_workEvt)
        {
            s_workEvt = CreateEventA(NULL, FALSE, FALSE, NULL);
            HANDLE t = CreateThread(NULL, 0, DumpWorker, NULL, 0, NULL); if (t) CloseHandle(t);
        }
        s_alloc->Reset(); s_list->Reset(s_alloc, NULL);
        D3D12_TEXTURE_COPY_LOCATION dst = {}; dst.pResource = s_readback; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = s_foot;
        D3D12_TEXTURE_COPY_LOCATION srcL = {}; srcL.pResource = bb; srcL.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; srcL.SubresourceIndex = 0;
        s_list->CopyTextureRegion(&dst, 0, 0, 0, &srcL, NULL);
        s_list->Close();
        // the game's rendering of this frame first (direct queue), then the copy, then the worker
        dq->Signal(s_fence, ++s_fenceV);
        s_copyQ->Wait(s_fence, s_fenceV);
        ID3D12CommandList* lists[] = { s_list };
        s_copyQ->ExecuteCommandLists(1, lists);
        s_copyQ->Signal(s_done, ++s_doneV);
        s_done->SetEventOnCompletion(s_doneV, s_doneEvt);
        s_dumpAt = now; ++s_dumpN;
        SetEvent(s_workEvt);
        ok = true;
    } while (0);
    if (bb) bb->Release(); if (sc3) sc3->Release(); if (dq) dq->Release();
    if (!ok) InterlockedExchange(&s_busy, 0);
}
