# Failure semantics

Failures are classified: invalid request, unsupported path, resource exhausted, quota exceeded, path unavailable, backend failure, transient transport, integrity failure, cancellation, stale generation, permission denied, timeout (external), permanent failure.

- Retry is bounded; no infinite retries. The copy of one chunk is repeated up to `retry_limit` times with a growing pause (1 ms to 64 ms). A failed verification is not repeated.
- `transient_transport` / `path_unavailable` / `resource_exhausted` / `backend_failure` are retryable categories.
- A failure before commit releases reservations and staging, preserves the source, and never claims destination authority.
- Cancellation is first-class; a transfer that completes is never reported as cancelled, and vice versa. Once `cancel` has returned success the transfer does not complete. A cancelled or failed transfer may have written a part of the destination.
- Source and destination ranges that share bytes without being the same range are refused.
- A TCP client collects the bytes in a file next to the destination and moves it into place at the end: after a failure the destination is what it was before. The server reports success only when the client has confirmed that.
