#pragma once
#include "ffprotocol/Commands.h"
#include "ffprotocol/Frame.h"

namespace ffprotocol {

// The only StructVersion this build understands. Wire evolution across
// negotiated protocol versions ({2,1}, {2,2}, {2,3} in Version.h and
// Commands.h) uses additive MessageType values rather than changing
// StructVersion, so each message type retains a single exact-length layout.
constexpr uint16_t kCurrentStructVersion = 1;

enum class FrameValidationResult {
    Valid,
    RejectedOversizedFrame,
    RejectedUnknownMessageType,
    RejectedUnsupportedStructVersion,
};

// Validates a decoded frame header before any payload parsing or handler
// dispatch. Uses bounds-checked lookups (ToMessageType) rather than
// indexing a jump table by the raw, untrusted wire integer (spec
// "Frame and Input Validation" / task 2.5).
FrameValidationResult ValidateFrame(const FrameHeader& header) noexcept;

} // namespace ffprotocol
