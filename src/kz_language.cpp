#include "kz_language.h"

#include "ps2_runtime.h"
#include "ps2_syscalls.h"

#include <cstdio>
#include <cstring>

namespace
{
    // GetOsdConfigParam / SetOsdConfigParam exchange one word through guest memory. The word used here is in the unused
    // kernel area below the runtime arena (kz_main.cpp) and is put back afterwards.
    constexpr uint32_t kScratch = 0x0007FFF0u;
    constexpr uint32_t kLanguageShift = 16u;
    constexpr uint32_t kLanguageMask = 0x1Fu << kLanguageShift;

    uint32_t withLanguage(uint32_t osdConfig, KzLanguage language)
    {
        return (osdConfig & ~kLanguageMask) | (static_cast<uint32_t>(language) << kLanguageShift);
    }
}

void kzLanguageInstall(PS2Runtime &runtime, KzRegion region, KzLanguage language)
{
    if (region != KzRegion::Eu)
    {
        if (language != KzLanguage::English)
            std::printf("[kz] language: the setting is only for %s; this disc keeps its own\n", kzRegionSerial(KzRegion::Eu));
        return;
    }
    uint8_t *rdram = runtime.memory().getRDRAM();
    uint32_t saved, config;
    std::memcpy(&saved, rdram + kScratch, sizeof(saved));
    R5900Context ctx{};
    ctx.r[4] = _mm_set_epi64x(0, kScratch); // $a0
    ps2_syscalls::GetOsdConfigParam(rdram, &ctx, &runtime);
    std::memcpy(&config, rdram + kScratch, sizeof(config));
    config = withLanguage(config, language);
    std::memcpy(rdram + kScratch, &config, sizeof(config));
    ps2_syscalls::SetOsdConfigParam(rdram, &ctx, &runtime);
    std::memcpy(rdram + kScratch, &saved, sizeof(saved));
    std::printf("[kz] language: console system language %u\n", static_cast<unsigned>(language));
}

int kzLanguageSelfTest()
{
    int failures = 0;
    const auto check = [&](bool condition, const char *label)
    {
        if (!condition)
        {
            std::fprintf(stderr, "[selftest] FAIL: %s\n", label);
            ++failures;
        }
    };
    check(withLanguage(0xFFFFFFFFu, KzLanguage::English) == 0xFFE1FFFFu, "language replaces only its own field");
    check(withLanguage(0x00012010u, KzLanguage::Dutch) == 0x00062010u, "language keeps the other console settings");
    return failures;
}
