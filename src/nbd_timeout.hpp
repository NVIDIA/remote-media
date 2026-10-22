// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
#pragma once

#include <optional>

// nbd-client -t, in seconds. The kernel closes the NBD socket when one
// request stays in flight longer than this. JSON "Timeout" overrides it
// when the value is positive. 30s drops Artifactory-backed installs on a
// single stalled range read, so the default has to outlast those reads.
inline constexpr int defaultNbdClientTimeoutSec = 300;

inline int effectiveNbdClientTimeoutSec(const std::optional<int>& timeout)
{
    if (timeout.has_value() && *timeout > 0)
    {
        return *timeout;
    }
    return defaultNbdClientTimeoutSec;
}
