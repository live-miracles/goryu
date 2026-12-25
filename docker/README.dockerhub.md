# Goryu

A tiny SRT server with bonding, for Linux. An encoder sends one stream over several network
links as a bonded SRT group; Goryu accepts the group on one port and merges the legs into a
single deduplicated stream. With `reader_port`, SRT readers on the same host pull the streams
from it. With the two `output_` keys, it relays each stream to your server under the same
`streamid`, which puts bonding in front of SRS, MediaMTX and Restreamer's engine: they reject
a bonded group on their own.

## Run

To run it as a relay, create `goryu.json` (`output_port` is your server's SRT port, for
example `8890` for MediaMTX or `10080` for SRS):

```json
{
  "input_host": "0.0.0.0",
  "input_port": 10081,
  "output_host": "127.0.0.1",
  "output_port": 8890,
  "status_port": 8081,
  "passphrase": ""
}
```

```bash
docker run -d --name goryu --network host --restart unless-stopped \
  -v "$PWD/goryu.json:/etc/goryu/goryu.json:ro" nandisha0/goryu:4.1
curl http://127.0.0.1:8081/status
```

Host networking is needed because the status API listens on `127.0.0.1` only. The config
must be readable by uid 10001, the user Goryu runs as. It holds the passphrase, so let
no one else read it: `sudo chown 10001 goryu.json && sudo chmod 600 goryu.json` (edit it
with `sudo` from then on). Open the input port for UDP.

## Tags

`X.Y.Z` is an exact release, `X.Y` follows the newest patch of a minor version, and
`latest` the newest release. Pin an exact version for anything long-lived. linux/amd64
only, like the release. Each image installs the matching GitHub release and checks its
checksum.

## More

Source, documentation, the list of servers tested and how to send a bonded stream:
<https://github.com/live-miracles/goryu>
