#pragma once
#include <cstdint>
#include <string>

namespace Log {

bool Init(const std::wstring& dir);
bool Enabled();
void Write(const char* fmt, ...);
void Flush();
void Shutdown();
// 当 (category, key) 在最近 window_ms 内未记录过时返回 true.
bool Seen(const char* category, uint64_t key, uint32_t window_ms);
uint64_t NowMs();

}  // namespace Log
