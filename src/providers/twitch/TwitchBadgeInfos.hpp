// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include <boost/container/flat_map.hpp>
#include <QString>

namespace chatterino {

/// Extra data of badges (the "badge-info" tag), by badge key. Usually empty or
/// a single entry.
///
/// Every message has one of these. A flat_map doesn't allocate while it's
/// empty, unlike std::unordered_map (at least in MSVC's implementation).
using TwitchBadgeInfos = boost::container::flat_map<QString, QString>;

}  // namespace chatterino
