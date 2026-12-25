# Benchmarks

Goryu in [serve mode](../2-usage/1-configuration.md#serving-readers) next to SRS and MediaMTX,
doing the one thing all three do: take one plain SRT stream and serve it to many SRT readers.

## Results

2026-12-25, Google Cloud `c3-standard-22` (Intel Xeon Platinum 8481C), each server alone on 4
physical cores (8 threads). One 10 Mbit/s publisher. CPU and memory are the median of three
runs, with the range.

| Readers | Server | CPU (cores) | Memory (MB) | Frames lost |
|---|---|---|---|---|
| 10 | Goryu 4.1.0 | 0.12 (0.12 to 0.12) | 11 | 0 |
| | SRS 7.0-r0 | 0.11 (0.10 to 0.11) | 34 | 0 |
| | MediaMTX 1.23.0 | 0.22 (0.22 to 0.22) | 53 | 0 |
| 50 | Goryu | 0.40 (0.35 to 0.41) | 21 | 0 |
| | SRS | 0.43 (0.43 to 0.43) | 66 | 0 |
| | MediaMTX | 0.75 (0.75 to 0.75) | 71 (69 to 72) | 0 |
| 100 | Goryu | 0.78 (0.72 to 0.78) | 34 | 0 |
| | SRS | 0.84 (0.83 to 0.84) | 107 | 0 |
| | MediaMTX | 1.64 (1.63 to 1.64) | 96 (92 to 100) | 0 |

The most readers of which none lost a frame, in three runs of 20 s and one of 60 s, and what
happened at the next step:

| Server | Readers | With 25 more |
|---|---|---|
| Goryu | 200 | Every reader lost frames and was closed as [too slow](../3-operations/1-reliability.md#how-many-readers) |
| SRS | 175 | Every reader lost frames or fell behind; all stayed connected |
| MediaMTX | 125 | 24 of 150 readers lost frames, most of them disconnected; the others lost nothing |

## Reading them

- **The servers do not do the same work.** Goryu and SRS pass the MPEG-TS on as it came.
  MediaMTX takes it apart and builds a new one for each reader, which is what lets it serve the
  same stream over other protocols.
- **Goryu and SRS are close, because both send with libsrt.** It sends everything that leaves
  a port from one thread, so a faster core should raise their limit and more cores should not.
  MediaMTX uses an SRT library in Go and more than two cores, so its limit may move with their
  number. Neither was tested.
- **Goryu fails hardest past its limit.** At 225 readers it lost all of them, not the 25
  too many, so stay well below. [Reliability](../3-operations/1-reliability.md#how-many-readers)
  has the figures for a laptop, where the limit is lower.
- **It is one narrow case.** SRS and MediaMTX serve readers on other hosts, other protocols and
  recordings; Goryu serves SRT on its own host. Goryu accepts a bonded publisher, which the
  others reject; the publisher here was plain, since all three had to accept it. Not measured: several
  streams, encryption, packet loss on the network, readers that come and go, latency.
- We write Goryu, and we chose the case. The script is there so that you can check it, or
  measure your own.

## Method

`scripts/benchmark.sh` runs the published Docker images, pinned by digest, one at a time and in
rotating order.

- **Configuration:** each server's defaults, with protocols other than SRT off as far as it
  allows and no encryption. The clients ask for 200 ms of latency, and SRS is set to the same; Goryu's
  publisher port uses its fixed 240 ms.
- **Stream:** 1080p25 H.264 and AAC, encoded beforehand, sent in 1316-byte messages at a
  constant 10 Mbit/s.
- **Loss:** each reader compares every video frame with the original: a gap in the timestamps
  or in the continuity counters, or a payload of another size, is a lost frame. Frames that
  were never delivered count too. Lost audio is not looked for.
- **CPU and memory:** the container's CPU time from its cgroup, and the largest resident memory
  of the server process, over 20 s that start 5 s after the last reader connected.
- **The load generator** has cores of its own. A run is thrown away when it used more than 80 %
  of them, dropped packets itself or sent late, or when the hypervisor took CPU away. None was,
  and it never used more than 19 %.
- **The limit** is searched in steps of 50 readers, then 25.

## Run it

Needs an idle Linux machine with Docker, ffmpeg and jq, and at least 4 physical cores; with
fewer than 8 the server gets half of them. A laptop slows down as it gets hot, so do not compare
its numbers with these.

```bash
bash scripts/build-local.sh                # once: the image that builds the load generator
sudo bash scripts/benchmark.sh selftest    # packets left out on purpose: are they noticed?
sudo bash scripts/benchmark.sh quick       # does it all work?
sudo bash scripts/benchmark.sh load        # the first table
sudo bash scripts/benchmark.sh limit       # the second one
```

The top of the script lists the settings, such as the number of readers and the servers. The
60 s runs were `BENCH_SECONDS=60 BENCH_REPEATS=1` with `load`. Results and logs go to
`objs/bench/`.
