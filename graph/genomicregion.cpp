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

#include "genomicregion.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <string_view>

namespace graph {

namespace {

std::string_view trimView(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front())))
        sv.remove_prefix(1);
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back())))
        sv.remove_suffix(1);
    return sv;
}

bool endsWith(std::string_view str, std::string_view suffix) {
    return str.size() >= suffix.size() &&
           str.compare(str.size() - suffix.size(), suffix.size(), suffix) == 0;
}

io::Result<uint64_t> parseCoordinateValue(std::string_view raw) {
    raw = trimView(raw);
    if (raw.empty())
        return io::makeUnexpected("Empty coordinate value");

    std::string clean;
    clean.reserve(raw.size());
    for (char c : raw) {
        if (c == ',' || c == '_')
            continue;
        clean.push_back(c);
    }
    if (clean.empty())
        return io::makeUnexpected("Invalid coordinate: '" + std::string(raw) + "'");

    uint64_t multiplier = 1;
    std::string lower;
    lower.reserve(clean.size());
    for (char c : clean)
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));

    std::string_view numPart(clean);
    if (endsWith(lower, "mb") || endsWith(lower, "m")) {
        multiplier = 1000000ULL;
        numPart.remove_suffix(endsWith(lower, "mb") ? 2 : 1);
    } else if (endsWith(lower, "kb") || endsWith(lower, "k")) {
        multiplier = 1000ULL;
        numPart.remove_suffix(endsWith(lower, "kb") ? 2 : 1);
    } else if (endsWith(lower, "bp")) {
        numPart.remove_suffix(2);
    }

    if (numPart.empty())
        return io::makeUnexpected("Missing numeric value in coordinate '" + std::string(raw) + "'");

    if (numPart.find('.') != std::string_view::npos) {
        // Parse decimal with suffixes (e.g., 85.4M)
        char *endPtr = nullptr;
        std::string tmp(numPart);
        double val = std::strtod(tmp.c_str(), &endPtr);
        if (endPtr != tmp.c_str() + tmp.size() || !std::isfinite(val) || val < 0.0)
            return io::makeUnexpected("Invalid coordinate '" + std::string(raw) + "'");
        long double scaled = static_cast<long double>(val) * static_cast<long double>(multiplier);
        if (scaled > static_cast<long double>(std::numeric_limits<uint64_t>::max()))
            return io::makeUnexpected("Coordinate overflow in '" + std::string(raw) + "'");
        return static_cast<uint64_t>(std::llround(scaled));
    }

    uint64_t baseVal = 0;
    auto [ptr, ec] = std::from_chars(numPart.data(), numPart.data() + numPart.size(), baseVal);
    if (ec != std::errc{} || ptr != numPart.data() + numPart.size())
        return io::makeUnexpected("Invalid numeric coordinate '" + std::string(raw) + "'");

    if (baseVal > std::numeric_limits<uint64_t>::max() / multiplier)
        return io::makeUnexpected("Coordinate overflow in '" + std::string(raw) + "'");
    return baseVal * multiplier;
}

} // namespace

io::Result<GenomicRegion> GenomicRegion::parse(const std::string &spec) {
    std::string_view sv = trimView(spec);
    if (sv.empty())
        return io::makeUnexpected("Empty region specification");

    size_t colonPos = sv.rfind(':');
    if (colonPos == std::string_view::npos || colonPos == 0 || colonPos + 1 >= sv.size()) {
        return io::makeUnexpected(
            "Expected '<target>:<start>-<end>' (e.g. 'chr1:1000-5000' or 'CHM13#0#chr1:100k-200k'), got '" +
            std::string(sv) + "'");
    }

    std::string_view target = trimView(sv.substr(0, colonPos));
    std::string_view coords = trimView(sv.substr(colonPos + 1));

    GenomicRegion region;
    size_t firstHash = target.find('#');
    if (firstHash == std::string_view::npos) {
        region.contig = std::string(target);
    } else {
        size_t secondHash = target.find('#', firstHash + 1);
        region.sample = std::string(target.substr(0, firstHash));
        if (secondHash == std::string_view::npos) {
            region.contig = std::string(target.substr(firstHash + 1));
        } else {
            std::string_view hapStr = target.substr(firstHash + 1, secondHash - firstHash - 1);
            if (!hapStr.empty()) {
                uint32_t hapVal = 0;
                auto [hptr, hec] = std::from_chars(hapStr.data(), hapStr.data() + hapStr.size(), hapVal);
                if (hec != std::errc{} || hptr != hapStr.data() + hapStr.size()) {
                    return io::makeUnexpected("Invalid haplotype index '" + std::string(hapStr) +
                                              "' in '" + std::string(target) + "'");
                }
                region.haplotype = hapVal;
            }
            region.contig = std::string(target.substr(secondHash + 1));
        }
    }

    if (region.contig.empty())
        return io::makeUnexpected("Empty contig name in region '" + std::string(sv) + "'");

    // Supported coordinate formats:
    // 1. start-end
    // 2. start..end
    // 3. center+-halfwin or center±halfwin (e.g. chr1:100k+-50k)
    // 4. start+length (e.g. chr1:100k+100k)
    if (size_t pmPos = coords.find("+-"); pmPos != std::string_view::npos) {
        auto center = parseCoordinateValue(coords.substr(0, pmPos));
        if (!center) return io::makeUnexpected(center.error());
        auto half = parseCoordinateValue(coords.substr(pmPos + 2));
        if (!half) return io::makeUnexpected(half.error());
        region.start = (*center > *half) ? (*center - *half) : 0;
        region.end = (*center <= std::numeric_limits<uint64_t>::max() - *half)
                         ? (*center + *half)
                         : std::numeric_limits<uint64_t>::max();
    } else if (size_t uniPm = coords.find("\xC2\xB1"); uniPm != std::string_view::npos) {
        auto center = parseCoordinateValue(coords.substr(0, uniPm));
        if (!center) return io::makeUnexpected(center.error());
        auto half = parseCoordinateValue(coords.substr(uniPm + 2));
        if (!half) return io::makeUnexpected(half.error());
        region.start = (*center > *half) ? (*center - *half) : 0;
        region.end = (*center <= std::numeric_limits<uint64_t>::max() - *half)
                         ? (*center + *half)
                         : std::numeric_limits<uint64_t>::max();
    } else if (size_t plusPos = coords.find('+'); plusPos != std::string_view::npos) {
        auto startVal = parseCoordinateValue(coords.substr(0, plusPos));
        if (!startVal) return io::makeUnexpected(startVal.error());
        auto lenVal = parseCoordinateValue(coords.substr(plusPos + 1));
        if (!lenVal) return io::makeUnexpected(lenVal.error());
        region.start = *startVal;
        region.end = (*startVal <= std::numeric_limits<uint64_t>::max() - *lenVal)
                         ? (*startVal + *lenVal)
                         : std::numeric_limits<uint64_t>::max();
    } else if (size_t dotsPos = coords.find(".."); dotsPos != std::string_view::npos) {
        auto startVal = parseCoordinateValue(coords.substr(0, dotsPos));
        if (!startVal) return io::makeUnexpected(startVal.error());
        auto endVal = parseCoordinateValue(coords.substr(dotsPos + 2));
        if (!endVal) return io::makeUnexpected(endVal.error());
        region.start = *startVal;
        region.end = *endVal;
    } else if (size_t dashPos = coords.find('-'); dashPos != std::string_view::npos) {
        auto startVal = parseCoordinateValue(coords.substr(0, dashPos));
        if (!startVal) return io::makeUnexpected(startVal.error());
        auto endVal = parseCoordinateValue(coords.substr(dashPos + 1));
        if (!endVal) return io::makeUnexpected(endVal.error());
        region.start = *startVal;
        region.end = *endVal;
    } else {
        return io::makeUnexpected("Expected start-end, start..end, center+-halfwin, or start+len after ':' (got '" +
                                  std::string(coords) + "')");
    }

    if (region.end <= region.start) {
        return io::makeUnexpected("Region end (" + std::to_string(region.end) +
                                  ") must be greater than start (" + std::to_string(region.start) + ")");
    }

    return region;
}

io::Result<GenomicRegion> GenomicRegion::parse(const QString &spec) {
    return parse(spec.toStdString());
}

std::string GenomicRegion::targetName() const {
    if (sample.empty())
        return contig;
    if (haplotype.has_value())
        return sample + "#" + std::to_string(*haplotype) + "#" + contig;
    return sample + "#" + contig;
}

std::string GenomicRegion::toString() const {
    return targetName() + ":" + std::to_string(start) + "-" + std::to_string(end);
}

} // namespace graph
