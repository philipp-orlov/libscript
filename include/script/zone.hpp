// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The local time zone of Date, when the host keeps its own. By default it is the C library's (TZ and the system's
// zone). Windows' C library knows no named zones such as America/New_York, so a host that has the zone's offsets (from
// ICU, say) gives them here.
#pragma once

#include <string>

namespace script {

struct LocalZone
{
    /// The offset from UTC in milliseconds at the instant `utc` (milliseconds since 1970). Null: the C library's offset
    /// (a host that gives only the name).
    double (*offset)(double utc, const void* data) = nullptr;
    /// The zone's short name at `utc` for Date's text ("EST"); null or empty for none.
    std::string (*name)(double utc, const void* data) = nullptr;
    /// What the two functions get. It has to stay valid for the rest of the process: dates of other threads may still
    /// read it after a later setLocalZone.
    const void* data = nullptr;
};

/// Every context's local zone from now on, on every thread. A LocalZone{} gives the C library's zone back.
void setLocalZone(const LocalZone& zone);

/// To be called after `tzset`, or when the system's zone is another now: dates keep the C library's offsets they have
/// looked up. (Without the call they look again after a few hundred uses.)
void localZoneChanged() noexcept;

/// A `LocalZone::name` (`data` is not read): the long English name of the local zone at `utc`, from the system's ICU, as
/// JavaScriptCore writes it in Date's text ("Pacific Standard Time"). The zone is that of TZ, else the system's.
/// With no ICU, or in a build without `Intl`: the C library's short name (none on Windows).
std::string icuZoneName(double utc, const void* data);
/// Loads the system's ICU now, as the first use of `Intl` does. Whether it is there (false in a build without `Intl`).
bool icuLoaded();

}  // namespace script
