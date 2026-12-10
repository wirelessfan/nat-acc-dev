# Fast NAT asynchronous TX ownership

## Failure and fix

Fast NAT previously wrapped an ingress `uni_netbuf` in a stack-local
`pbuf_custom`. AIC WiFi zero-copy TX retains the pbuf until asynchronous TX
completion. Returning from the Fast NAT sender invalidated the descriptor;
releasing the ingress netbuf also invalidated its payload. The captured
PREFETCH_ABORT occurred when WiFi completion called an overwritten custom
free callback through that expired descriptor.

The wrapper now lives in the ingress netbuf's 32-byte cookie, with a
compile-time size check. It holds one additional netbuf reference. The
sender drops its pbuf reference after `linkoutput()`, and drops the ingress
reference when the frame is consumed. The custom callback drops the wrapper's
netbuf reference only after the final pbuf reference is released.

This introduces neither a per-packet heap allocation nor a payload copy on
the normal zero-copy path. The existing direct virtio TX path keeps its own
retain/reclaim ownership. USB can retain the backing netbuf independently;
WiFi can retain the pbuf. Posted USB RX slots remain unavailable until only
their permanent slot reference remains.

## Submission boundary

Only failures before `linkoutput()` are eligible for frame restoration and
slow-path fallback. Once `linkoutput()` is called, an error is consumed and
counted in `tx_fail`, not `forwarded`. The frame and cookie are not restored
or repurposed while an egress might still own them. Ownership-ambiguous errors
also keep their client rate-limit reservation; refunding it could allow queued
packets to transmit without a rate budget. Client byte accounting therefore
conservatively includes these submissions even if they are ultimately dropped.

Inspection of the supplied DW and D40L private AIC libraries establishes
that `aic_tx_start()` can release a rejected packet synchronously or return
an error while keeping a queued packet. An unconditional error rollback of
the driver's pbuf reference would therefore be unsafe. Completion/cleanup
continues to own that reference. This does not guarantee eventual completion
under a stalled bus, lost confirmation, or unsafe shutdown.

Bridge egress is resolved to one physical port before rewriting/submission.
Unknown destinations, flooding, multi-port masks, CPU-port masks and unusable
ports remain on the normal path. The Ethernet source MAC remains that of the
logical LAN bridge. The selected physical port performs TX accounting;
the bypassed bridge output counters are not updated for these fast frames.

WiFi validates real headroom for external uni-netbuf payloads instead of
using `pbuf_add_header_force()`. Chained pbufs, unknown external storage and
insufficient headroom use a contiguous copy. Oversized private-header plus
frame lengths are rejected before a 16-bit pbuf allocation can truncate.

## Incremental checksum updates

Fast NAT rewrites the IPv4 source/destination address, one transport port and
the TTL. The checksums were previously recomputed across the complete IPv4
header and transport segment, which is O(segment length) per packet. The
rewrite now uses the RFC 1624 word-delta update `HC' = ~(~HC + ~m + m')` with
end-around-carry folding, touching only the changed 16-bit words; the
transport payload is neither read nor written. The original address, port and
TTL words are snapshotted before the rewrite, and the IPv4 header and
transport checksums are updated independently.

Special values follow the wire rules: an IPv4 UDP checksum of zero stays
disabled and untouched, a computed UDP zero is stored as `0xFFFF`, and a TCP
checksum of `0x0000` is a valid checksum that updates normally. A delta update
preserves an existing checksum error instead of masking it the way a full
recomputation would, so ingress paths must deliver completed (non-offloaded)
checksums, as both the USB and virtio ingress paths already assume for
classification.

`tools/tests/run_fast_nat_checksum_regressions.py` extracts the production
helpers and rewrite path, then compares whole frames against an independent
byte-wise full recomputation under Unicorn. Memory hooks assert the payload is
untouched, and the RFC 1624 worked example is checked directly.

## Executable regressions

`tools/tests/run_tx_regressions.py` extracts and cross-compiles the current
production functions for ARM32, then executes them with Unicorn. Install
`pyelftools` and `unicorn==2.1.4` in an external Python environment; provide
`arm-none-eabi-gcc` on PATH, via `--cc`, or in the repository toolchain location.
Run:

```text
python tools/tests/run_tx_regressions.py
```

The 111 cases cover delayed and immediate completion, retained and synchronous
error returns, pre-submit rollback, rate-budget handling, posted references,
bridge destination masks, and WiFi headroom/copy boundaries. Drivers, lwIP
allocation/refcounting, ARP/FDB and accounting services are test doubles;
this does not exercise real DMA, interrupts, cache maintenance or concurrency.

## On-device validation

Build with both options enabled:

```text
-DU560_FAST_NAT_DEFAULT_ENABLE=ON
-DU560_FAST_NAT_FORWARD_ENABLE=ON
```

After boot, use the AP CLI:

```text
fastnat-diag reset
fastnat-diag
```

Confirm forwarding mode is enabled, then exercise WiFi and USB clients with
sustained downlink, uplink, and bidirectional traffic. Established eligible
flows should increment `fwd`; control packets and unresolved bridge
forwarding may still take the normal path. Queue/submission errors increase
`tx_fail` without retrying the rewritten packet through the slow path.

Include TX congestion, WiFi disconnect/reconnect, USB disconnect/reset,
and repeated traffic restart. Check for PREFETCH_ABORT/asserts, packet
corruption, monotonically declining free-buffer counts, and posted-slot
exhaustion. Once outstanding TX drains, buffer use should return to its
steady-state level; posted slots retain their permanent allocation reference.

Compare throughput and CPU load against Fast NAT disabled with the same
radio, USB, traffic and logging configuration. Build and mocked ownership
regressions do not establish hardware throughput or private-driver shutdown
correctness.
