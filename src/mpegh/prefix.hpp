// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>
#include <ooa/mpegh_stream.hpp>

#include <memory>
#include <string_view>

namespace ooa::mpegh {

// Read channel elements in transmission order, starting at ordinal zero
// on each AU or retry. Only a successful prefix advances prediction.
class Prefix {
public:
    virtual ~Prefix() = default;
    [[nodiscard]] virtual std::string_view read(BitReader&, std::size_t ordinal, bool independent) = 0;
    virtual void commit() noexcept = 0;
    virtual void reset() noexcept = 0;
    [[nodiscard]] virtual std::size_t bytes() const noexcept = 0;
};

[[nodiscard]] std::string_view make_fd_prefix(const MpeghConfig&, std::size_t preceding,
                                               std::unique_ptr<Prefix>&);

} // namespace ooa::mpegh
