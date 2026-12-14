// GLIDEPATH 0.7.8: uearchive.cpp - the engine's own (global) shaders from a UE 4 game's pak files
#pragma once
#include <string>
#include <vector>
// what a shader binds, as the engine stored it: the root signature follows from it
struct UeCounts { BYTE samplers = 0, srvs = 0, cbs = 0, uavs = 0, nSpaces = 0, spaces[32] = {}; bool vendor = false; };   // vendor: uses NVIDIA / AMD / Intel shader extensions
struct UeShader { std::vector<BYTE> code; UeCounts counts; std::vector<int> maps; };   // maps: the shader maps listing it (the engine keeps one per source file)
// paksDir: <Project>\Content\Paks. False with a reason when there is nothing that can be read.
bool UeGlobalShaders(const wchar_t* paksDir, std::vector<UeShader>& out, std::string& where, std::string& why);
// The full-screen effects made from the game's own materials (post-process materials): the project's shader archive, only the shader
// maps holding a vertex shader that draws a full-screen pass, only their vertex and pixel shaders. maps: UE_PROJECT_MAP + the map's number.
enum { UE_PROJECT_MAP = 1 << 24 };
bool UeFullscreenShaders(const wchar_t* paksDir, std::vector<UeShader>& out, std::string& where, std::string& why);
