// Coherence Observatory 1.0.0
// Copyright 2026 Summon Software Labs.
// Apache License 2.0 -- see LICENSE.
//
// Internal persistence entry points.  Not installed.

#ifndef COHERENCE_SRC_DETAIL_PERSISTENCE_HPP
#define COHERENCE_SRC_DETAIL_PERSISTENCE_HPP

#include <cstdint>
#include <filesystem>
#include <vector>

#include "coherence/error.hpp"
#include "coherence/persistence.hpp"
#include "detail/state.hpp"

namespace sol::coherence::detail {

/// Encodes durable structural state into a complete state file image.  Performs
/// no I/O.  An image that could not be loaded again is refused.
Result<std::vector<std::uint8_t>> encode_state(const State& state,
                                               const PersistenceOptions& options,
                                               PersistenceReport* report);

/// Writes a state file image, through a temporary file and an atomic
/// replacement unless the options say otherwise.
Status write_state(const std::filesystem::path& path, const std::vector<std::uint8_t>& image,
                   const PersistenceOptions& options);

/// Reads a state file image.
Result<std::vector<std::uint8_t>> read_state(const std::filesystem::path& path,
                                             const PersistenceOptions& options);

/// Applies a state file image with conservative recovery.
///
/// The image is fully parsed and validated into staging storage first; \p state
/// is modified only after the whole image has been accepted.  A failed load
/// therefore cannot partially apply.
Result<PersistenceReport> apply_state(State& state, const std::vector<std::uint8_t>& image,
                                      const PersistenceOptions& options);

}  // namespace sol::coherence::detail

#endif  // COHERENCE_SRC_DETAIL_PERSISTENCE_HPP
