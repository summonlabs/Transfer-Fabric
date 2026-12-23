# Staging

Transfer Fabric owns two bounded staging pools: **host** and **pinned host**. They exist only to support transfer execution, not as a general allocator.

- Bounded total bytes, with a high-water mark.
- Exact-size reuse (free list) improves hit rate.
- Allocation failure returns `resource_exhausted`; the transfer fails or is deferred, never overallocates.
- `drain` frees the idle buffers and `wait_idle` waits until idle. A buffer that is still in use stays accounted for.
- A transfer holds `pipeline_depth` buffers of one chunk per staging step.
- Pinned staging uses `cudaMallocHost` when a CUDA device is available; otherwise it falls back to pageable and reports honestly.
