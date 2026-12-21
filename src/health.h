// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// What the machine can say about itself, for the Status message. Every field is left out where the system does not
// tell (these are Linux and Raspberry Pi sources).
#include <oss/protocol.h>

namespace oss {
/// cpu_temp_c, throttled (the Raspberry Pi firmware's flags: under-voltage and throttling, now and since boot),
/// wifi_dbm, clock_synced, clock_error_us.
void addHealth(Fields& f);
}
