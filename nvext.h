// GLIDEPATH 0.7.10: NVIDIA's shader extensions in pipelines Glidepath builds itself (nvext.cpp)
#pragma once
#include <windows.h>
#include <d3d12.h>

// What the shaders of one pipeline need: 0 nothing, 1 the extension at u<slot>, space<space>, -1 the extension, place unknown
struct NvExt { int state = 0; UINT slot = 0, space = 0; };

void NvExtInit(void (*log)(const char*, ...));
void NvExtAdd(NvExt& e, const void* code, size_t n);   // one more shader of the pipeline
void NvExtMerge(NvExt& e, const NvExt& other);
bool NvExtKnown(const NvExt& e);                       // false: leave this pipeline to the game (asks the driver nothing)

// Switches the extension on for this thread while one pipeline is built. ok = false: don't build it here.
struct NvExtScope
{
    ID3D12Device* dev; bool ok, on;
    NvExtScope(ID3D12Device* d, const NvExt& e);
    ~NvExtScope();
    NvExtScope(const NvExtScope&) = delete;
    NvExtScope& operator=(const NvExtScope&) = delete;
};
