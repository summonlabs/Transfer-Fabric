# Security and adversarial robustness

The runtime treats all input as untrusted:

- Transfer IDs are 128-bit and never reused; forged/unknown ids are rejected.
- Endpoint handles carry a generation; stale/forged/wrong-generation handles are rejected.
- Ranges, offsets, and lengths use checked arithmetic; out-of-bounds and overflow requests are rejected before any copy.
- The framed transport validates magic, version, and every payload length against a bound before allocation; malformed frames are rejected; partial frames are handled; peer-provided lengths are never trusted.
- Path-parent components (`..`) are rejected for file endpoints and for the paths a TCP client asks for.
- Domain and backend allowlists gate admission. `name_space` and `principal` are labels: they are kept with the transfer and are not checked.
- The TCP server listens on the loopback address only, takes its port exclusively, and serves any file its user can read. It has no authentication.
- A peer that stays silent is given up after a limit (`set_timeout`, 30 seconds by default).
- Zero-length edge cases, huge frame claims, truncated frames, and checksum mismatches are covered by tests.
