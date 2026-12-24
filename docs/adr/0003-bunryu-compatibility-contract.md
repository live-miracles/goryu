# The status API, config keys and release asset are a contract with Bunryu

[Bunryu](https://github.com/live-miracles/bunryu) pins a Goryu release, generates `goryu.json` and mirrors the status API's field names and `null` rules in its own code, and this repository cannot see that code. So the release asset name (`goryu-linux-x86_64.tar.gz` and `checksums.sha256`), the `goryu.json` keys and the status API shape are interfaces. Adding a status field is safe; renaming or removing one, or changing its meaning or nullability, is a breaking change that needs a major version and a note to the Bunryu side.

The command line `goryu <srt-input-uri> <srt-output-uri>` was part of the contract until it was removed for 4.0.0, with `SRT_BONDING_STATUS_PORT`. Bunryu always starts Goryu with `goryu.json` and nobody else was known to use the form, while it was a second configuration format with its own parser and its own mistakes, and it put the passphrase in the process's arguments.
