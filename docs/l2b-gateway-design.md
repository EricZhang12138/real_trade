# L2b — Real, they host (Phase E) — Design Spec

Dec 22, 2026 · Draft for sign-off

Implements Tier **L2b** from [execution-tiers-design.md](execution-tiers-design.md) §6/§10. L2b is L2a with the
doorway swapped: same `L2aEngine` sequencer, same shm rings, same BroadcastLog, same tape/replay — plus a
**network gateway** in front, and the deliberate inversion of L2a's fairness promise: hardware and network
distance ARE the edge.

## Locked decisions

| id | decision | rationale |
|---|---|---|
| **D-E1** | **The gateway is an `L2aClient` bridged to sockets.** Per remote participant the gateway holds one `L2aClient` (the existing shm handles) and two TCP connections; three bridge threads shuttle bytes: socket→order ring (rx), ack ring→socket (tx), BroadcastLog→socket (md). | Zero new transport in the engine. `L2aEngine`, the tape, `l2a_replay` are reused unchanged — "only the doorway changes" is literal. SPSC roles hold: one rx thread per order ring (single producer), one tx thread per ack ring (single consumer), per-thread MD cursors. |
| **D-E2** | **Two sessions per participant** — an order session (OrderWire up, AckWire down) and an MD session (MdWire down), like a real exchange's order-entry + market-data split. Fixed 64-byte records on the wire, no framing bytes (the structs already are the protocol). TCP + `TCP_NODELAY`. | One socket would need a mux byte and break the 64 B frames; two keeps every read an exact record. TCP first — UDP MD multicast is a later realism upgrade. |
| **D-E3** | **Session start = `HelloWire`** (64 B: magic, kind order/md, participant, token). Wrong token/participant/duplicate → disconnect. Order rx enforces a **per-second rate limit**; over-limit messages are dropped and acked `reject reason 3` (gateway-injected, never reaches the core or the tape). | Minimum viable auth + abuse control. TLS, kill-switch, DDoS posture are deploy hardening [E-open], not Phase E scope. |
| **D-E4** | **Arrival = sequencer ring-pull, as in L2a.** The gateway does not stamp ingress ts in v1; a message's place in line is when the sequencer pulls it from the ring. Per-client bridge threads are symmetric, so gateway-internal skew is unbiased; the network edge (the thing L2b measures) lands in the ring earlier/later and is fully captured. | Keeps `SeqMsg` production in exactly one trusted place. Gateway ingress stamping (and MD over UDP) are the two known realism upgrades [E-open]. |
| **D-E5** | **Reproducibility unchanged:** the tape records what the sequencer saw; `l2a_replay` reproduces an L2b match bit-identically. The feed is *not* latency-equalized — MD tx threads write per-socket and the wire does the rest. | The L2a/L2b split IS this inversion (tiers §12): L2a equalizes (fair), L2b embraces distance (real). |

## Shape

```
remote box                      gateway (host)                    host (as in L2a)
C++ bot ── TCP order ──▶ rx thread ─▶ order ring ─▶ ┐
        ◀─ TCP acks ──── tx thread ◀─ ack ring  ◀── ┤ L2aEngine: sweep → cntvct stamp
        ◀─ TCP md ────── md thread ◀─ BroadcastLog ◀┘ (ts,seq) → MatchCore → tape
```

New files: `tp/l2b_gateway.hpp/.cpp` (gateway), `tp/l2b_client.hpp` (socket client, same interface as
`L2aClient`), `BasicBot<Client>` extracted from `L2aBot` so the same bot code runs on either transport,
`tests/test_l2b.cpp`, `apps/l2b_race.cpp` (`serve` / `client` modes for the cross-machine run).

## Done-when (tiers §10 Phase E)

A remote client competes through the gateway; the network edge is measurable (an on-box client beats a
cross-link client for pick-offs; the Mac over the USB link vs a nano-local bot is the live demo); auth
rejects bad tokens; the rate limiter drops floods without touching the tape; the recorded tape replays
bit-identical. All existing suites stay green.

## Open [E-open]

All folded into [/TODO.md](../TODO.md): protocol gaps (ingress timestamps, UDP/multicast MD) and the
submission model under item 1; TLS/kill-switch/DDoS under item 3's security review.
