# Conformance tests against the real FCU

Standard test suites of other projects, run against the firmware on the FCU revision 3 board
(`fcu-rev3-hwtest` build, `tools/hwtest --serve`): they check the protocols against the
specifications, independently of our own tests. The tools are installed in
`build/conformance` (not in git); the server under test is started with

    dotnet run --project tools/hwtest -- --console COMx --serve net|wsecho [--no-broker]

which flashes the image, serves DHCP, DNS, SNTP (and the MQTT broker unless `--no-broker`)
and prints `ready` once port 443 answers from the PC.

| Suite | Protocol | Server under test | How | Result (13.12.2026) |
|---|---|---|---|---|
| tlsfuzzer (tlslite-ng from git) | TLS 1.3 | `fcu_net` | `emulation/conformance/tlsfuzzer_sweep.py` (all `test_tls13_*` scripts, ECDSA wrapper `tlsfuzzer_ecdsa.py`) | 14 of 57 scripts fully green, see below |
| testssl.sh 3.2 (Docker `drwetter/testssl.sh:3.2`) | TLS configuration | `fcu_net` | `--add-ca <ca.pem> --add-host fcu.local:<ip> https://fcu.local/` | grade A+ (96): TLS 1.3 only, X25519/P-256, AES-128-GCM and ChaCha20 |
| Autobahn\|Testsuite 25.10.1 (Docker `crossbario/autobahn-testsuite`) | WebSocket (RFC 6455) | `fcu_net_wsecho` | `wstest -m fuzzingclient`, cases 1-7 and 10 (9, 12, 13: performance and compression) | 240 of 247 OK or informational |
| Eclipse Paho MQTT test broker (`paho.mqtt.testing`) | MQTT 3.1.1 | `fcu_net`, its MQTT client | `emulation/conformance/paho_interop.py` with `--serve net --no-broker` | 6/6, no violation of the 31 normative statements the broker checked |
| ssh-audit | SSH | `fcu_net` | `ssh-audit 192.168.250.2` | findings: NIST P-256 for key exchange and host key, MACs encrypt-and-MAC |

## Findings that were fixed

Each with a regression test (commit 1ab3bec, 23d3a70, 099f192 and the one after):

- TLS: a failed handshake ended with RST, which discards the alert on Windows (alert + FIN now);
  wolfSSL closed silently on several record errors (`WOLFSSL_EXTRA_ALERTS`); a client may send
  2^14-byte records (two 16.7 KB pool blocks).
- TCP: the table filled with TIME_WAIT (a new SYN now takes the oldest one); data after our FIN
  that nobody reads could hold up the peer's FIN (`discard_input()`); 12 connection slots were
  too few under load (20).
- WebSocket: no UTF-8 check of text (1007), close frames not validated, reserved control
  opcodes accepted, pongs and replies dropped when the frame queue was full.

## What remains, and why

- **Autobahn** 1.1.6-8, 1.2.6-8, 10.1.1: messages of 64 KB. The server refuses them cleanly with
  1009 (`MaxMessage` 512 bytes per session, a deliberate RAM limit).
- **tlsfuzzer**, by design not offered: TLS 1.2 and older (`version_negotiation`, `non_support`),
  groups other than X25519/P-256 (`ffdhe_*`, `*brainpool*`, `obsolete_curves`, `crfg_curves`,
  `ecdhe_curves`; these scripts expect `illegal_parameter` for groups we do not support, we send
  `handshake_failure`), other signature schemes (`rsa*`, `eddsa`, P-384/P-521 in `ecdsa_support`),
  AES-256 and CCM (`symetric_ciphers`, half of `finished`), PSK, session tickets and 0-RTT
  (`psk_*`, `session_resumption`, `connection_abort` after NewSessionTicket, `0rtt_garbage`),
  client certificates and certificate compression (`certificate_*`, `post_handshake_auth`; these
  need `-k/-c`), ML-KEM (`mlkem`: needs kyber-py). `lengths` expects an echo server
  (`openssl s_server -rev`), `shuffled_extentions` and one case of `record_layer_limits` expect a
  HelloRetryRequest the server never needs.
- **tlsfuzzer, open in wolfSSL**: no alert before the close for a second ChangeCipherSpec
  (`multiple_ccs_messages`, VERSION_ERROR), zero-length application data interleaved in the
  handshake (`zero_length_data`, PARSE_ERROR) and ClientHellos of tens of kilobytes
  (`unrecognised_groups`, `large_number_of_extensions`, INCOMPLETE_DATA). The connection is
  refused correctly, only the alert is missing: to be reported upstream.
