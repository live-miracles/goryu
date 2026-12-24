# What a bad-link scenario of scripts/test-e2e.sh needs around the relay, which is mounted
# into it: tc for the impairment, and curl, jq and ss for the checks.
FROM ubuntu:22.04@sha256:0a9887931b0e38af2e3487ed39e29436b0535c4f3f52e57745baaf79d1898956
# Retried together: apt-get update exits 0 when a mirror cannot be resolved.
RUN for i in 1 2 3 4 5; do \
        apt-get update -q \
        && DEBIAN_FRONTEND=noninteractive apt-get install -y -q --no-install-recommends curl iproute2 jq \
        && break; \
        [ "$i" -lt 5 ] || exit 1; \
        echo "apt attempt $i failed, retrying"; sleep $((i * 5)); \
    done \
    && rm -rf /var/lib/apt/lists/*
