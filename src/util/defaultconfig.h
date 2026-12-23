// Distributed under the MIT software license, see the accompanying file COPYING.
#ifndef ORGANICLIFE_UTIL_DEFAULTCONFIG_H
#define ORGANICLIFE_UTIL_DEFAULTCONFIG_H

#include "fs.h"

// Publish a complete first-run configuration without overwriting an existing file.
void CreateDefaultConfig(const fs::path& path, bool background);

#endif
