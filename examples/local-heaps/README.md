# Local heap examples

Five scripts. Run one with `miser examples/local-heaps/NAME.lisp`.

The numbers below are from arm64 macOS with 4 performance and 4
efficiency cores, under a load average of 5 to 6 from other work. Times
varied by 10 to 20% between runs.

## [pauses.lisp](pauses.lisp)

A worker answers 500 requests beside a cache of 132 MB. Each request
builds about 3 MB of records and drops them. A second thread reads the
clock in a loop and records the longest stall between two readings.

| Requests run in                      | Global collections | Longest stall | Stalls over 1 ms | Time           |
|--------------------------------------|--------------------|---------------|------------------|----------------|
| the global heap                      | 42                 | 44 to 49 ms   | 33 to 39         | 1.65 to 1.67 s |
| a local heap each                    | 0                  | 0.3 to 0.6 ms | 0                | 1.96 to 2.00 s |
| a local heap each, `:gc-threshold 0` | 0                  | 0.1 to 1.8 ms | 0 or 1           | 1.46 to 1.51 s |

Ranges are over four runs.

In the global heap, records that survive a minor collection become old,
and only a major collection frees them. A major collection traces the
cache, so its pause grows with the cache. In a local heap the records
are freed when the request ends, and the global heap is not collected.

The second row is slower than the first: a heap collects itself every
megabyte by default, and each collection traces all that is live in it.
With `:gc-threshold 0` the heap is never collected, and is freed whole
when the request ends.

The 1.8 ms stall in the third row happened once, and is probably the
operating system's, since nothing is collected there and no thread is
stopped. Runs on a more heavily loaded machine had stalls of 2 to 117 ms
in both local rows.

## [limits.lisp](limits.lisp)

Eight fibers take turns on one thread, each in a heap made with
`:hard-limit 8000000`. Each parses its input into a tree. The input of
connection 5 never ends.

```
connection 7: parsed 20000 nodes, in 2.2 MB, 2 collections of its heap
...
connection 0: parsed 20000 nodes, in 2.2 MB, 2 collections of its heap
connection 5: refused, over its budget, in 0.1 MB, 5 collections of its heap

Heaps still alive: 0
Memory the global heap holds: 1.2 MB before, 1.2 MB after
```

The fiber that passes its limit gets a `storage-condition` in its own
code and handles it with `handler-case`. Its heap is released whole, and
the other seven finish.

## [sharing.lisp](sharing.lisp)

A library that knows nothing of heaps keeps parsed templates in a
global `equal` hash table, pushes onto a global log, and stores its
last output in a slot of a global CLOS instance. A request calls it
from a local heap after making a megabyte of scratch data.

```
In the heap:  "hello world from a local heap, after 20000 strings"
  heap of the template NIL, of a fresh list #<MISER-FIBER:HEAP request ...>
  the heap allocated 1317 KB and shared 544 bytes in 6 stores
After release: "hello world from a local heap, after 20000 strings"
  the log: ((:RENDER "hello NAME from a local heap, after COUNT strings"))
  the same template object: T
```

The write barrier shared the 544 bytes that the library kept, where
they were. The other 1.3 MB was freed with the heap.
`heap-bytes-shared` reports how much a heap has shared. A heap that
shares most of what it allocates does worse than the global heap.

## [threads.lisp](threads.lisp)

Each thread does 200 of the jobs of `pauses.lisp`. Seconds of real
time, three runs:

| Threads | Global heap      | A local heap per thread |
|---------|------------------|-------------------------|
| 1       | 0.38, 0.37, 0.38 | 0.33, 0.34, 0.33        |
| 2       | 0.65, 0.64, 0.65 | 0.39, 0.39, 0.39        |
| 4       | 1.22, 1.24, 1.27 | 0.59, 0.59, 0.60        |
| 8       | 2.65, 2.66, 2.65 | 1.30, 1.28, 1.31        |

A collection of the global heap stops every thread, and a collection
of a local heap stops none. Four threads take 3.3 times as long as one
in the global heap, and 1.8 times in local heaps. One fast core was
running other work, and the row for 8 threads also uses the efficiency
cores.

## [messages.lisp](messages.lisp)

Four worker threads each count the words in the chunks of text they are
sent, and reply with a hash table. Every worker and the coordinator has
a heap. A message is copied into the heap of its receiver.

```
worker   allocated   collections   shared
     0       48 MB            44        0
     1       48 MB            44        0
     2       48 MB            44        0
     3       48 MB            44        0
coordinator shared 0 bytes
  0 GCs
```

No heap shared anything across 400 requests and 400 replies, so the
script has no lock on its data. Each of the 176 collections was of one
worker's heap, and the global heap was not collected.

## Cost to a program that makes no heap

Instructions retired by a whole process, least of five runs, on `main`
at `851fa82` and with local heaps. The same binary varies by up to 1%
between runs, and by more on the first line.

| Program                                     | main     | local heaps |        |
|---------------------------------------------|----------|-------------|--------|
| start and exit                              | 27.81 M  | 27.82 M     | 0.0%   |
| 1M lists of 10 conses                       | 902.2 M  | 903.6 M     | +0.2%  |
| 5M stores with `(setf svref)`               | 389.8 M  | 390.1 M     | +0.1%  |
| the same with `MISER_JIT=0`                 | 1224.4 M | 1298.9 M    | +6.1%  |
| 200 full collections, 11,000 objects live   | 3008.9 M | 3021.9 M    | +0.4%  |
| 3M calls of `fill` on a vector of 8         | 3272.6 M | 2585.6 M    | -21.0% |
| 3M vectors of 8 with `:initial-element`     | 2934.2 M | 2245.7 M    | -23.5% |
| 3M calls of `replace` between vectors of 8  | 6566.5 M | 5716.2 M    | -13.0% |
| 200 jobs of `threads.lisp`, global heap     | 6966.6 M | 6989.4 M    | +0.3%  |
| 300k strings from `with-output-to-string`   | 4003.4 M | 4024.2 M    | +0.5%  |
| 100k adjustable vectors grown to 64         | 6090.3 M | 5975.0 M    | -1.9%  |
| 30k hash tables grown to 100 keys           | 7062.8 M | 7155.8 M    | +1.3%  |
| 200k calls of `format` to a string          | 9593.0 M | 9600.7 M    | +0.1%  |

The `MISER_JIT=0` line is a loop of stores in the interpreter, which
tests the stack's guard on each. `fill` and `replace` on simple vectors
now store in one loop. Peak memory of each program was the same to
within 4%.

The [application benchmarks](../../tests/bench), as instructions
retired by the workload. The median of six runs of each build, three
for `compile-coalton`:

| Workload          | main      | local heaps |        | Spread of one build |
|-------------------|-----------|-------------|--------|---------------------|
| `idle`            | 31.1 M    | 26.2 M      | -15.9% | 58%                 |
| `log`             | 771.7 M   | 772.2 M     | +0.1%  | 1.7%                |
| `compression`     | 11,383 M  | 11,348 M    | -0.3%  | 3.8%                |
| `imago`           | 1,714 M   | 1,721 M     | +0.4%  | 1.3%                |
| `fft`             | 1,081 M   | 1,077 M     | -0.4%  | 1.2%                |
| `reals`           | 28,590 M  | 28,519 M    | -0.2%  | 0.6%                |
| `sudoku`          | 20,281 M  | 20,561 M    | +1.4%  | 3.6%                |
| `mallet`          | 139,092 M | 139,585 M   | +0.4%  | 2.2%                |
| `maxima`          | 3,391 M   | 3,363 M     | -0.8%  | 10.6%               |
| `compile-coalton` | 620,411 M | 624,602 M   | +0.7%  | 1.1%                |
| `load-coalton`    | 16,847 M  | 17,060 M    | +1.3%  | 23%                 |

No workload differs by more than its spread. Peak memory was within 3%
except on `fft` (-4.0%), `maxima` (+5.8% in one round of runs and +0.9%
in another) and `load-coalton` (+4.9% and +4.1%). The cause of the
`load-coalton` increase is not known.

Size in bytes, arm64 macOS, built with libffi:

| File               | main      | local heaps |              |
|--------------------|-----------|-------------|--------------|
| `build/miser`      | 4,217,650 | 4,236,018   | +18 KB, 0.4% |
| `build/miser-vm`   | 419,896   | 454,776     | +35 KB, 8.3% |
| `build/miser.mir`  | 3,750,170 | 3,760,983   | +11 KB, 0.3% |
| `miser-fiber.tape` | 37,386    | 64,345      | +27 KB       |

The Lisp side is in the `miser-fiber` module. A program that does not
load it carries the 35 KB in the VM and the 11 KB in the world.
