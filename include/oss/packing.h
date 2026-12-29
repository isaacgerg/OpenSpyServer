// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// The zstd and xz wrappers of Iq blocks, from the system's libzstd and liblzma. They are in their own library,
// oss_packing, so that oss stays standard C++ only. A build without one of the two libraries leaves its wrapper out.
#include <oss/protocol.h>

namespace oss {

/// The wrappers this build has, to give to packIq and decodeIq.
const Packing& systemPacking();
/// How hard they compress from now on: zstd's level (3 to start with) and xz's preset (1; 0 to 9).
void setPackingLevels(int zstdLevel, int xzPreset);

} // namespace oss
