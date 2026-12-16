// Copyright 2026 BandageNG Contributors
//
// This file is part of Bandage-NG.
//
// Bandage-NG is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// Bandage-NG is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with Bandage.  If not, see <http://www.gnu.org/licenses/>.

#pragma once

#include "program/llvm.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace graph {

struct GenomicRegion {
    std::string sample;
    std::optional<uint32_t> haplotype;
    std::string contig;
    uint64_t start = 0; // 0-based inclusive
    uint64_t end = 0;   // 0-based exclusive

    static bandage::Expected<GenomicRegion> parse(std::string_view spec);
    static bandage::Expected<uint64_t> parseCoordinate(std::string_view spec);

    [[nodiscard]] std::string toString() const;
    [[nodiscard]] std::string targetName() const;
};

} // namespace graph
