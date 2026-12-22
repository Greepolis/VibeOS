# Memory manager

Portable, in layers, each with its own lock. The page tables of a real machine
are reached through `kernel/arch/x86_64/mm_bridge.c`.

| File | Layer |
| --- | --- |
| `frame.c` | Physical frames: the one owner of the free list and the reference counts |
| `vmspace.c` | Address spaces: the only writer of page-table entries |
| `rmap.c` | Which entries map a frame |
| `vma.c` | The regions of an address space |
| `backing.c` | The page cache and what is behind a page |
| `swapmap.c`, `swaparea.c`, `anon.c` | Swap: its slots, where they are on disk, and paging out |
| `reclaim.c` | What to take back when memory is short |
| `stats.c`, `usage.c` | Counters, and what memory is used for now |
| `pmm.c` | An early page allocator that only the host tests call |

Design, invariants and decisions: [docs/mm](../../docs/mm/README.md).
`scripts/dev/check-mm-layering.sh` checks the layering.
