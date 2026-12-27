#pragma once
#define NM_PSRAM_BSS
namespace NightMare
{
namespace TaskMemory
{
template <typename F>
void onInternalStack(F &&f) { f(); }
}
}
