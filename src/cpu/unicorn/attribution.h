// Attribution probes (CHAMPAGNE_ATTRIBUTION builds only); see attribution.cpp.
#pragma once
#include <cstddef>
#include <cstdint>
#include <unicorn/unicorn.h>
namespace champagne::cpu::unicorn::probe {
void attach(uc_engine*, void* owner);
void detach(uc_engine*);
void forget(uc_engine*, const void* thread);
void objc(uc_engine*, uint64_t start, uint64_t end);
void begin(uc_engine*, const void* thread);
// The block hook's argument (a tag while counting) as an instruction count.
uint32_t instructions(uc_engine*, uint32_t argument);
void fault(uc_engine*, uc_mem_type);
}  // namespace champagne::cpu::unicorn::probe
