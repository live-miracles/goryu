# A refused SRT option stops the relay at startup

Every SRT option Goryu applies is checked, and a refusal by libsrt ends startup with an error instead of being skipped. An earlier version ignored libsrt's refusal of a too-short passphrase (it must be 10 to 79 bytes), so a configured but invalid passphrase left the whole relay, input and output, running without encryption and accepting callers that sent none. For a live relay, refusing to start is the lesser failure.

The downstream connection is the exception. Its options are applied again on every connect, when other streams may be live, so a refusal there fails that connect, which is retried, and does not stop the relay ([Refused SRT options](../3-operations/1-reliability.md#refused-srt-options)).
