#pragma once

// Game language ([Game] Language, KZ_LANGUAGE). The six-language European disc (SCES-52004) has no language menu: at boot
// it asks the console for its system language (sceScfGetLanguage) and uses that for texts and speech. The emulated console
// always answered English. The other discs are left alone: SCUS-97402 is English only and SCES-52893 asks at boot.

#include "kz_config.h"
#include "kz_region.h"

#include <cstdint>

class PS2Runtime;

// Sets the emulated console's system language. Call after loadELF and before the game starts.
void kzLanguageInstall(PS2Runtime &runtime, KzRegion region, KzLanguage language);
int kzLanguageSelfTest();
