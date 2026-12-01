# The status API is loopback-only and unauthenticated, and each client gets 2 s

The status API binds `127.0.0.1` with no authentication, and its address is not configurable (only the port is). Any connection gets the whole snapshot, which holds streamids (often stream keys), each encoder's address and the downstream's reject reasons, so being reachable only from the host is the access control. Reaching it from another machine is deliberately not supported; use an SSH tunnel, or a reverse proxy that adds its own authentication.

One thread serves it, one client at a time, and that thread is joined at shutdown. A client therefore gets 2 s to send its request and 2 s to take the reply. Measured on 2026-10-30 before the limit: one local connection that sent nothing stopped the endpoint, and `SIGTERM` did not stop the relay within 13 s. Log lines about such clients are limited to 3 per minute, then a count.

## Consequences

In Docker the container needs host networking, because a published port cannot reach `127.0.0.1` inside it (see `docker/compose.yaml`). A slow but legitimate client waits behind others for up to 2 s each, which a poller every second or more does not notice.

Loopback does not stop a browser on the host, or one with an SSH tunnel to the port, from being used against it: a page whose hostname is rebound to `127.0.0.1` (DNS rebinding) becomes same-origin with the endpoint and can read the snapshot. This is a known and accepted risk (security scan of 2026-11-30, F4). The standard fix is to answer only requests whose `Host` header is `127.0.0.1`, `localhost` or `[::1]`. It was not taken because:

- In Bunryu, the main deployment, Bunryu polls the endpoint itself on a server where no one browses, and a tunnel to the port is occasional and short-lived.
- What leaks is streamids and encoder addresses. With the passphrase set, as Bunryu always sets it, a streamid alone is not enough to publish.
- The check would make Goryu parse requests for the first time, and a reverse proxy that passes the public hostname through (Caddy does by default) would get `403` until it is reconfigured.

Operators should not browse the web from the relay host, should close a tunnel to the status port when they are done with it, and should put authentication on any reverse proxy in front of it (a rebound page does not have its credentials). Take the `Host` check if the endpoint ever reports something more sensitive or the deployments change.
