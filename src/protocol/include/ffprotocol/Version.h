#pragma once
#include <cstdint>

namespace ffprotocol {

// Independent of the product build version (design.md D6) -- tracks only
// the shape of the wire protocol itself.
struct ProtocolVersion {
    uint16_t major;
    uint16_t minor;
};

// The version this build of the library implements. Minor moved 2.0 -> 2.1
// for allocated-size-storage-accuracy: a {2,1} peer understands the V2 MFT
// scan records (ScanRecordBatchV2) and V3 USN records (JournalRecordBatchV3)
// that carry allocated size. Minor moved 2.1 -> 2.2 for
// index-durability-false-success-closure: a {2,2} peer understands the
// additive ScanFailed terminal message. Minor moved 2.2 -> 2.3 for
// scan-generation-integrity-and-residual-certification-closure: a {2,3}
// peer understands the additive ScanAttemptStarted ordering barrier. Because major is the only
// compatibility gate and negotiation takes the per-component min, a 2.2 peer
// talking to a 2.1-or-older peer keeps the legacy ScanComplete terminal on
// every successful path and receives no terminal at all for a failed scan
// (legacy-protocol-correctness-and-raw-volume-cancellation-closure D3): the
// failure is not representable to that peer, so the service ends the
// connection instead of writing a false-success ScanComplete -- the same
// shape as the service's SendJournalBatch major-1 branch, which omits a
// reply-only type an older peer cannot parse.
constexpr ProtocolVersion kCurrentProtocolVersion{2, 3};

// Major must match, or be exactly one behind current, to absorb staged
// enterprise rollouts across one release cycle (design.md D6). Minor is
// purely additive and never gates compatibility.
bool IsVersionCompatible(ProtocolVersion local, ProtocolVersion peer) noexcept;

// allocated-size-storage-accuracy D3: true when a peer that negotiated
// `v` understands the additive allocated-size wire records (V2 MFT scan
// records and V3 USN records). The single gate the service checks when
// choosing which record layouts to emit.
constexpr bool ProtocolSupportsAllocatedSize(ProtocolVersion v) noexcept {
    return v.major > 2 || (v.major == 2 && v.minor >= 1);
}

// index-durability-false-success-closure D1, corrected by
// legacy-protocol-correctness-and-raw-volume-cancellation-closure D3: true
// when a peer that negotiated `v` understands the additive ScanFailed
// terminal message. Successful scans still emit ScanComplete for every
// version; for a failed scan, peers < {2,2} cannot parse ScanFailed, so the
// service emits no terminal and closes the connection instead of sending a
// false-success ScanComplete.
constexpr bool ProtocolSupportsScanFailure(ProtocolVersion v) noexcept {
    return v.major > 2 || (v.major == 2 && v.minor >= 2);
}

// scan-generation-integrity-and-residual-certification-closure 3.4: true
// when a peer can parse the service-to-engine scan-start ordering barrier.
// The barrier is a distinct reply-only message, so a pre-{2,3} peer never
// needs to reinterpret a completion or failure payload.
constexpr bool ProtocolSupportsScanAttemptStarted(ProtocolVersion v) noexcept {
    return v.major > 2 || (v.major == 2 && v.minor >= 3);
}

} // namespace ffprotocol
