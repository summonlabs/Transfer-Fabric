# Scheduling

The scheduler is bounded and priority-aware: a multi-level FIFO queue over a fixed worker pool, a bounded queue depth, and deterministic shutdown.

- No busy spin, no unbounded queues, no hidden thread explosion.
- Workers are created once; `shutdown` drains pending tasks then joins all workers.
- `submit` is asynchronous: it queues a driver task and returns.
- Transfers that wait for a dependency are not in the queue. They have the same bound (`max_queued_transfers`) of their own.
- `TransferOptions::priority` decides the order; where it is `normal`, `TransferPolicy::queue_priority` does.
