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

#include <lexy/action/parse.hpp>
#include <lexy/callback.hpp>
#include <lexy/dsl.hpp>
#include <lexy/grammar.hpp>
#include <lexy/input/string_input.hpp>
#include <lexy_ext/report_error.hpp>

#include <algorithm>
#include <cctype>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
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

struct ParsedCoord {
    uint64_t value = 0;
    bool overflow = false;
};

enum class IntervalKind {
    Range,
    CenterPlusMinus,
    StartLength
};

struct IntervalRhs {
    IntervalKind kind = IntervalKind::Range;
    ParsedCoord coord;
};

struct ParsedInterval {
    IntervalKind kind = IntervalKind::Range;
    ParsedCoord lhs;
    ParsedCoord rhs;
};

struct ParsedTarget {
    std::string_view first;
    std::optional<std::string_view> second;
    std::optional<std::string_view> third;
};

struct ParsedRegion {
    ParsedTarget target;
    ParsedInterval interval;
};

uint64_t scaleCoordinate(uint64_t intPart,
                         std::optional<std::string_view> fracDigits,
                         uint64_t multiplier,
                         bool &overflow) {
    const uint64_t maxVal = std::numeric_limits<uint64_t>::max();
    if (intPart > maxVal / multiplier) {
        overflow = true;
        return 0;
    }

    uint64_t total = intPart * multiplier;
    if (!fracDigits || fracDigits->empty())
        return total;

    constexpr size_t kMaxFracDigits = 9;
    const size_t usedDigits = std::min(fracDigits->size(), kMaxFracDigits);
    uint64_t fracNum = 0;
    uint64_t denom = 1;
    for (size_t i = 0; i < usedDigits; ++i) {
        fracNum = fracNum * 10 + static_cast<uint64_t>((*fracDigits)[i] - '0');
        denom *= 10;
    }
    if (fracDigits->size() > kMaxFracDigits && (*fracDigits)[kMaxFracDigits] >= '5')
        ++fracNum;

    // fracNum <= 10^9 and multiplier <= 10^6, so fracNum * multiplier <= 10^15 (fits in uint64_t).
    const uint64_t scaledFrac = (fracNum * multiplier + denom / 2) / denom;
    if (total > maxVal - scaledFrac) {
        overflow = true;
        return 0;
    }
    return total + scaledFrac;
}

namespace grammar {
    namespace dsl = lexy::dsl;

    struct frac_digits {
        static constexpr auto name = "fractional digits";
        static constexpr auto rule = dsl::capture(dsl::digits<>);
        static constexpr auto value = lexy::as_string<std::string_view>;
    };

    struct unit_multiplier {
        struct mb {
            static constexpr auto rule =
                dsl::ascii::case_folding(LEXY_LIT("m")) >> dsl::if_(dsl::ascii::case_folding(LEXY_LIT("b")));
            static constexpr auto value = lexy::constant(std::uint64_t{1000000});
        };
        struct kb {
            static constexpr auto rule =
                dsl::ascii::case_folding(LEXY_LIT("k")) >> dsl::if_(dsl::ascii::case_folding(LEXY_LIT("b")));
            static constexpr auto value = lexy::constant(std::uint64_t{1000});
        };
        struct bp {
            static constexpr auto rule = dsl::ascii::case_folding(LEXY_LIT("bp"));
            static constexpr auto value = lexy::constant(std::uint64_t{1});
        };

        static constexpr auto rule = dsl::p<mb> | dsl::p<kb> | dsl::p<bp> | (dsl::else_ >> dsl::nullopt);
        static constexpr auto value = lexy::callback<std::uint64_t>(
            [](std::uint64_t mult) { return mult; },
            [](lexy::nullopt) { return std::uint64_t{1}; });
    };

    struct coord_value {
        static constexpr auto name = "coordinate value";
        static constexpr auto rule =
            dsl::integer<std::uint64_t>(dsl::digits<>.sep(LEXY_ASCII_ONE_OF(",_"))) +
            dsl::opt(dsl::period >> dsl::p<frac_digits>) +
            dsl::p<unit_multiplier>;
        static constexpr auto value = lexy::callback<ParsedCoord>(
            [](std::uint64_t intPart, std::optional<std::string_view> frac, std::uint64_t mult) {
                bool ov = false;
                uint64_t v = scaleCoordinate(intPart, frac, mult, ov);
                return ParsedCoord{v, ov};
            });
    };

    struct single_coordinate {
        static constexpr auto name = "genomic coordinate";
        static constexpr auto rule = dsl::p<coord_value> + dsl::eof;
        static constexpr auto value = lexy::forward<ParsedCoord>;
    };

    struct interval_rhs {
        struct pm_ascii {
            static constexpr auto rule =
                LEXY_LIT("+-") >> dsl::while_(dsl::ascii::space) + dsl::p<coord_value>;
            static constexpr auto value = lexy::callback<IntervalRhs>(
                [](ParsedCoord rhs) { return IntervalRhs{IntervalKind::CenterPlusMinus, rhs}; });
        };
        struct pm_unicode {
            static constexpr auto rule =
                LEXY_LIT("\xC2\xB1") >> dsl::while_(dsl::ascii::space) + dsl::p<coord_value>;
            static constexpr auto value = lexy::callback<IntervalRhs>(
                [](ParsedCoord rhs) { return IntervalRhs{IntervalKind::CenterPlusMinus, rhs}; });
        };
        struct start_len {
            static constexpr auto rule =
                dsl::lit_c<'+'> >> dsl::while_(dsl::ascii::space) + dsl::p<coord_value>;
            static constexpr auto value = lexy::callback<IntervalRhs>(
                [](ParsedCoord rhs) { return IntervalRhs{IntervalKind::StartLength, rhs}; });
        };
        struct range_dots {
            static constexpr auto rule =
                LEXY_LIT("..") >> dsl::while_(dsl::ascii::space) + dsl::p<coord_value>;
            static constexpr auto value = lexy::callback<IntervalRhs>(
                [](ParsedCoord rhs) { return IntervalRhs{IntervalKind::Range, rhs}; });
        };
        struct range_dash {
            static constexpr auto rule =
                dsl::lit_c<'-'> >> dsl::while_(dsl::ascii::space) + dsl::p<coord_value>;
            static constexpr auto value = lexy::callback<IntervalRhs>(
                [](ParsedCoord rhs) { return IntervalRhs{IntervalKind::Range, rhs}; });
        };

        static constexpr auto rule =
            dsl::p<pm_ascii> | dsl::p<pm_unicode> | dsl::p<start_len> | dsl::p<range_dots> | dsl::p<range_dash>;
        static constexpr auto value = lexy::forward<IntervalRhs>;
    };

    struct coord_interval {
        static constexpr auto name = "genomic interval";
        static constexpr auto rule =
            dsl::p<coord_value> + dsl::while_(dsl::ascii::space) + dsl::p<interval_rhs>;
        static constexpr auto value = lexy::callback<ParsedInterval>(
            [](ParsedCoord lhs, IntervalRhs rhs) {
                return ParsedInterval{rhs.kind, lhs, rhs.coord};
            });
    };

    struct target_spec {
        static constexpr auto name = "target sequence name";
        static constexpr auto name_char = dsl::ascii::graph - dsl::lit_c<'#'> - dsl::lit_c<':'>;

        struct part {
            static constexpr auto rule = dsl::identifier(name_char);
            static constexpr auto value = lexy::as_string<std::string_view>;
        };

        struct opt_part {
            static constexpr auto rule = dsl::capture(dsl::token(dsl::while_(name_char)));
            static constexpr auto value = lexy::as_string<std::string_view>;
        };

        struct hap_then_contig {
            static constexpr auto rule = dsl::lit_c<'#'> >> dsl::p<opt_part>;
            static constexpr auto value = lexy::forward<std::string_view>;
        };

        struct tail {
            static constexpr auto rule =
                dsl::lit_c<'#'> >> dsl::p<opt_part> + dsl::opt(dsl::p<hap_then_contig>);
            static constexpr auto value = lexy::callback<std::pair<std::string_view, std::optional<std::string_view>>>(
                [](std::string_view second, std::optional<std::string_view> third) {
                    return std::make_pair(second, third);
                });
        };

        static constexpr auto rule = dsl::p<part> + dsl::opt(dsl::p<tail>);
        static constexpr auto value = lexy::callback<ParsedTarget>(
            [](std::string_view first, std::optional<std::pair<std::string_view, std::optional<std::string_view>>> rest) {
                if (!rest)
                    return ParsedTarget{first, std::nullopt, std::nullopt};
                return ParsedTarget{first, rest->first, rest->second};
            });
    };

    struct hap_index {
        static constexpr auto name = "haplotype index";
        static constexpr auto rule = dsl::integer<std::uint32_t>(dsl::digits<>) + dsl::eof;
        static constexpr auto value = lexy::as_integer<std::uint32_t>;
    };

    struct region_spec {
        static constexpr auto name = "genomic region specification";
        static constexpr auto rule =
            dsl::p<target_spec> + dsl::while_(dsl::ascii::space) +
            dsl::lit_c<':'> + dsl::while_(dsl::ascii::space) +
            dsl::p<coord_interval> + dsl::eof;
        static constexpr auto value = lexy::callback<ParsedRegion>(
            [](ParsedTarget target, ParsedInterval interval) {
                return ParsedRegion{target, interval};
            });
    };
} // namespace grammar

template <typename Production>
bandage::Expected<typename decltype(Production::value)::return_type>
parseWithLexy(std::string_view input, const char *prefix) {
    std::string errMsg;
    auto sink = lexy_ext::report_error.to(std::back_inserter(errMsg));
    auto res = lexy::parse<Production>(lexy::string_input(input.data(), input.size()), sink);
    if (!res.has_value()) {
        while (!errMsg.empty() && (errMsg.back() == '\n' || errMsg.back() == '\r'))
            errMsg.pop_back();
        if (errMsg.empty())
            return bandage::createStringError(std::string(prefix) + " in '" + std::string(input) + "'");
        return bandage::createStringError(std::string(prefix) + ": " + errMsg);
    }
    return res.value();
}

} // namespace

bandage::Expected<uint64_t> GenomicRegion::parseCoordinate(std::string_view spec) {
    std::string_view sv = trimView(spec);
    if (sv.empty())
        return bandage::createStringError("Empty coordinate value");

    auto parsed = parseWithLexy<grammar::single_coordinate>(sv, "Invalid coordinate");
    if (!parsed)
        return parsed.takeError();
    if (parsed->overflow)
        return bandage::createStringError("Coordinate overflow in '" + std::string(sv) + "'");
    return parsed->value;
}

bandage::Expected<GenomicRegion> GenomicRegion::parse(std::string_view spec) {
    std::string_view sv = trimView(spec);
    if (sv.empty())
        return bandage::createStringError("Empty region specification");

    auto parsed = parseWithLexy<grammar::region_spec>(sv, "Invalid genomic region");
    if (!parsed)
        return parsed.takeError();

    if (parsed->interval.lhs.overflow || parsed->interval.rhs.overflow)
        return bandage::createStringError("Coordinate overflow in '" + std::string(sv) + "'");

    GenomicRegion region;
    if (!parsed->target.second) {
        region.contig = std::string(parsed->target.first);
    } else if (!parsed->target.third) {
        region.sample = std::string(parsed->target.first);
        region.contig = std::string(*parsed->target.second);
    } else {
        region.sample = std::string(parsed->target.first);
        std::string_view hapStr = *parsed->target.second;
        if (!hapStr.empty()) {
            auto hapRes = parseWithLexy<grammar::hap_index>(hapStr, "Invalid haplotype index");
            if (!hapRes)
                return hapRes.takeError();
            region.haplotype = *hapRes;
        }
        region.contig = std::string(*parsed->target.third);
    }

    if (region.contig.empty())
        return bandage::createStringError("Empty contig name in region '" + std::string(sv) + "'");

    const uint64_t a = parsed->interval.lhs.value;
    const uint64_t b = parsed->interval.rhs.value;
    const uint64_t maxVal = std::numeric_limits<uint64_t>::max();

    switch (parsed->interval.kind) {
        case IntervalKind::Range:
            region.start = a;
            region.end = b;
            break;
        case IntervalKind::CenterPlusMinus:
            region.start = (a > b) ? (a - b) : 0;
            region.end = (a <= maxVal - b) ? (a + b) : maxVal;
            break;
        case IntervalKind::StartLength:
            region.start = a;
            region.end = (a <= maxVal - b) ? (a + b) : maxVal;
            break;
    }

    if (region.end <= region.start) {
        return bandage::createStringError(
            "Region end (" + std::to_string(region.end) +
            ") must be greater than start (" + std::to_string(region.start) + ")");
    }

    return region;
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
