#pragma once

#include <string>
#include <filesystem>

#include "version.h"

inline HMODULE ExeModule  = nullptr;
inline HMODULE ThisModule = nullptr;

inline std::string ExeName;
inline std::filesystem::path ExePath;
inline std::filesystem::path FixPath;