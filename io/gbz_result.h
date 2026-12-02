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

#include <optional>
#include <string>
#include <utility>
#include <variant>

namespace io {

struct Unexpected {
    std::string message;
};

inline Unexpected makeUnexpected(std::string message) {
    return Unexpected{std::move(message)};
}

template <typename T>
class Result {
public:
    Result(const T &value) : m_storage(value) {}
    Result(T &&value) : m_storage(std::move(value)) {}
    Result(Unexpected error) : m_storage(std::move(error)) {}

    [[nodiscard]] bool has_value() const noexcept {
        return std::holds_alternative<T>(m_storage);
    }

    [[nodiscard]] explicit operator bool() const noexcept {
        return has_value();
    }

    T &value() & { return std::get<T>(m_storage); }
    const T &value() const & { return std::get<T>(m_storage); }
    T &&value() && { return std::get<T>(std::move(m_storage)); }

    T &operator*() & { return value(); }
    const T &operator*() const & { return value(); }
    T &&operator*() && { return std::get<T>(std::move(m_storage)); }

    T *operator->() { return &value(); }
    const T *operator->() const { return &value(); }

    [[nodiscard]] const std::string &error() const {
        return std::get<Unexpected>(m_storage).message;
    }

private:
    std::variant<T, Unexpected> m_storage;
};

template <>
class Result<void> {
public:
    Result() = default;
    Result(Unexpected error) : m_error(std::move(error.message)) {}

    [[nodiscard]] bool has_value() const noexcept { return !m_error.has_value(); }
    [[nodiscard]] explicit operator bool() const noexcept { return has_value(); }

    [[nodiscard]] const std::string &error() const { return *m_error; }

private:
    std::optional<std::string> m_error;
};

} // namespace io
