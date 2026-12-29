<img src=".github/assets/logo.png" alt="Goryu logo" width="96" align="right" />

# Goryu

_Goryu (合流, "confluence"): many network paths, one stream._

[![CI](https://github.com/live-miracles/goryu/actions/workflows/ci.yml/badge.svg)](https://github.com/live-miracles/goryu/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/live-miracles/goryu)](https://github.com/live-miracles/goryu/releases/latest)
[![Docker image](https://img.shields.io/badge/docker-ghcr.io%2Flive--miracles%2Fgoryu-2496ed?logo=docker&logoColor=white)](https://github.com/live-miracles/goryu/pkgs/container/goryu)
[![libsrt 1.5.6](https://img.shields.io/badge/libsrt-1.5.6-informational)](https://github.com/Haivision/srt)
[![License: MIT](https://img.shields.io/badge/license-MIT-green.svg)](LICENSE)

**A tiny SRT server with bonding.** SRT bonding sends one stream over several network links (two uplinks, two SIMs) so a failing link doesn't drop the stream. Goryu accepts a bonded group, or a plain single-link SRT caller, on one port and merges the legs into one deduplicated stream. What happens next is your choice:

- **Serve it:** programs on the same host [read the streams from Goryu](docs/2-usage/1-configuration.md#serving-readers) over SRT ([benchmarks](docs/4-reference/4-benchmarks.md) next to SRS and MediaMTX).
- **Relay it:** Goryu forwards ordinary SRT to your server under the same `streamid`. This adds bonding in front of SRS, MediaMTX and Restreamer's engine (datarhei Core), which reject a bonded group on their own.

<p align="center"><img src=".github/assets/how-it-works.svg" alt="Without Goryu a bonded SRT group over two links is rejected by SRS, MediaMTX and Restreamer. With Goryu, the legs are merged and the stream is either served to SRT readers on the same host or relayed to your server, which accepts it." width="900" /></p>

One C binary on [libsrt](https://github.com/Haivision/srt) 1.5.6, a short JSON config, and a loopback JSON status API with per-leg telemetry. It is also the bonded-SRT ingress of [Bunryu](https://github.com/live-miracles/bunryu). Walkthrough: [SRS, MediaMTX and Restreamer reject bonded SRT. Here is a relay that fixes it](https://live-miracles.github.io/blog/srs-mediamtx-restreamer-reject-bonded-srt/).

## Small footprint

<p align="center"><img src=".github/assets/footprint.svg" alt="Serving one 10 Mbit/s stream to 100 SRT readers, Goryu used 34 MB of memory and 0.78 CPU cores, SRS 107 MB and 0.84 cores, and MediaMTX 96 MB and 1.64 cores." width="900" /></p>

One narrow case on one machine, measured by us: see the [method, limits and all the results](docs/4-reference/4-benchmarks.md).

## Relay: works in front of

A bonded group was sent to each server directly and through Goryu, then the stream was read back from the server ([details](docs/2-usage/3-downstream-servers.md)):

| Server | Bonded group sent directly | Through Goryu |
|---|---|---|
| SRS 7.0.189 | rejected | accepted, stream read back |
| MediaMTX v1.21.2 | rejected | accepted, stream read back |
| datarhei Core 16.16.0 (Restreamer's engine) | rejected | accepted, stream read back |

Those runs used legs simulated on loopback. On real links:

- A real AJA BRIDGE LIVE encoder sending two legs across the internet (about 41 to 44 ms RTT, 22.6 Mbps per leg, packet loss on both legs) was accepted and forwarded to SRS by a deployed relay. That is the setup we run our live events on every day.
- Unplugging one of its two cables for 45 seconds left the stream flowing at the same rate, and the leg rejoined by itself.
- Not tested: a link that degrades under heavy loss rather than disconnecting.

You still need a sender that implements SRT bonding: see [Sending bonded SRT](docs/2-usage/2-sending-bonded-srt.md) for what can send one and a test caller you can run today. For SRTLA or a server with built-in bonding, see [Alternatives](docs/1-getting-started/3-alternatives.md).

## Features

- [Bonded and plain SRT](docs/1-getting-started/1-introduction.md) on one listener; the status API tells them apart.
- [Serve mode](docs/2-usage/1-configuration.md#serving-readers): SRT readers on the same host pull the streams; one slow reader loses only its own packets.
- [Relay mode](docs/2-usage/1-configuration.md#streamid-routing): each stream is forwarded to your SRT server under its own streamid.
- [Publish hook](docs/2-usage/1-configuration.md#publish-hook) (optional): an HTTP endpoint of yours decides, per streamid, who may publish.
- [Passphrase](docs/2-usage/1-configuration.md#passphrase) for the input and, unless you set `output_passphrase`, the downstream connection.
- [Per-leg telemetry](docs/4-reference/1-status-api.md): RTT, loss, latency, bandwidth and buffer occupancy for every leg, plus the output connection.
- [Built to stay up](docs/3-operations/1-reliability.md): bounded retry with backoff to the downstream, takeover of a stale publisher, readers that stay through an encoder's reconnect, and a hard cap on log volume.

## Quick start

No second uplink handy? `docker compose -f docker/compose.yaml --profile demo up --build` runs MediaMTX, Goryu and a bonded test sender, so you can watch the legs merge with no hardware ([details](docs/1-getting-started/2-install.md#docker)).

<p align="center"><img src=".github/assets/demo.gif" alt="Recording of the Docker demo: Goryu logs two bonded legs joining and the status API shows both running; one leg then closes, the log says so, and the stream keeps flowing at about 2 Mbit/s." width="880" /></p>

<sub>The demo's own output, replayed at twice the speed. The test sender closes its second leg after 25 s (`SENDER_ARGS="--drop-leg 1 --drop-after 25"`); the log line and the status come straight from Goryu v3.4.0.</sub>

```bash
curl -fsSL -o goryu.tar.gz https://github.com/live-miracles/goryu/releases/latest/download/goryu-linux-x86_64.tar.gz
mkdir goryu && tar -xzf goryu.tar.gz -C goryu && cd goryu
```

Create `goryu.json`, pointing `output_port` at your server's SRT port (for example `8890` for MediaMTX, `10080` for SRS):

```json
{
  "input_host": "0.0.0.0",
  "input_port": 10081,
  "output_host": "127.0.0.1",
  "output_port": 10080,
  "status_port": 8081,
  "passphrase": ""
}
```

To read the streams from Goryu instead, replace the two `output_` keys with [`reader_port`](docs/2-usage/1-configuration.md#serving-readers).

Run it, then check it is up (or use [Docker](docs/1-getting-started/2-install.md#docker)):

```bash
LD_LIBRARY_PATH=lib ./bin/goryu goryu.json
curl http://127.0.0.1:8081/status
```

Point a bonded sender at `srt://<host>:10081` with the `streamid` your server expects for a publish ([per server](docs/2-usage/3-downstream-servers.md#configure-the-streamid)). Once a stream is flowing, the status API shows each leg (a trimmed response from the loopback test above):

```json
{
  "streamId": "camera1/main",
  "inputActive": true,
  "outputConnected": true,
  "input": {
    "bonded": true,
    "legs": [
      { "ip": "127.0.0.1", "state": "running", "rttMs": 0.166, "recvLossTotal": 0, "rcvBufMs": 227 },
      { "ip": "127.0.0.2", "state": "running", "rttMs": 0.154, "recvLossTotal": 0, "rcvBufMs": 220 }
    ]
  }
}
```

If a leg fails, it leaves `legs[]` and `forwardedBytes` keeps growing; the downstream never notices. See [Install](docs/1-getting-started/2-install.md) for systemd and the firewall port, and [Configuration](docs/2-usage/1-configuration.md) for every field.

## Documentation

- **Getting started:** [Introduction](docs/1-getting-started/1-introduction.md) · [Install](docs/1-getting-started/2-install.md) · [Alternatives](docs/1-getting-started/3-alternatives.md)
- **Usage:** [Configuration](docs/2-usage/1-configuration.md) · [Sending bonded SRT](docs/2-usage/2-sending-bonded-srt.md) · [Downstream servers](docs/2-usage/3-downstream-servers.md)
- **Operations:** [Reliability](docs/3-operations/1-reliability.md)
- **Reference:** [Status API](docs/4-reference/1-status-api.md) · [Architecture](docs/4-reference/2-architecture.md) · [Development](docs/4-reference/3-development.md)

## Help

Ask questions and share ideas in [Discussions](https://github.com/live-miracles/goryu/discussions). Report bugs as [issues](https://github.com/live-miracles/goryu/issues/new/choose).

## License

[MIT](LICENSE). libsrt and OpenSSL are separate projects under their own licenses.
