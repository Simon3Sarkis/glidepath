// GLIDEPATH 0.7.8: directviews.cpp - [Fix] DirectStreamViews
#pragma once
#include <windows.h>
struct ID3D12Device;
void DirectViewsInit(const char* ini, void (*log)(const char*, ...));
bool DirectViewsOn();
void DirectViewsReal(ID3D12Device* dev);    // a device Windows made, as the mod gets it
void DirectViewsOuter(void* made);          // what the mod's D3D12CreateDevice gave the game
LONG DirectViewsFrame();                    // streaming copies since the last call
void DirectViewsEnd();
