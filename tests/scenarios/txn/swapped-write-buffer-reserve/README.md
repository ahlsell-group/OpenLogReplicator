One transaction larger than the memory pool, so it is swapped out and read back while the output is built. `write-buffer-min-mb` is above `min-mb` and more than a quarter of `max-mb`.

The reserve leaves less for the transaction than the swap threshold (75 % of `max-mb`). The parser then waited for memory before swapping started, nothing freed any, and OLR stopped with ERROR 10017 "out of memory" without sending the transaction. Swapping now starts before only the reserve is left.

The crash from the same ticket (the builder took a chunk of its reserve from a pool without a free one, ERROR 10014, VIVU, 2026-12-15) depends on how many chunks happen to be free. `MemoryReserveTest` covers it.
