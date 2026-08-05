#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <windows.h>
#include <intrin.h>

#include <string>
#include <string_view>
#include <format>
#include <filesystem>
#include <iostream>
#include <fstream>
#include <vector>
#include <span>
#include <algorithm>
#include <charconv>
#include <optional>
#include <mutex>
#include <atomic>

#include <safetyhook.hpp>
#include "logger.h"