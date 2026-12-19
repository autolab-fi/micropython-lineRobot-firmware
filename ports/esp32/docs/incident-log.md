# ESP32 incident log v1

Send `{"command":"incident-log"}` on the robot's existing authenticated MQTT
system input. The system output is a non-retained JSON message with type
`incident-log`, schema version `v`, the current `boot_id`, `uptime_ms` and
`events` in chronological order. Ignore responses from another boot when
correlating a live command. The reader does not acknowledge Stop or change
state. Use the existing per-device topic permissions.

Each entry contains milliseconds since the corresponding boot (modulo 2^32),
event code and numeric detail. A boot marker separates epochs. If that marker
has rolled out of the ring the earlier epoch cannot be identified precisely.

| Code | Event | Detail |
|---|---|---|
| 1 | Boot | ESP-IDF reset reason |
| 2 | Wi-Fi disconnected | ESP-IDF disconnect reason, 65535 if unavailable |
| 3 | IP acquired | 0 |
| 4 / 5 | MQTT disconnected / connected | 0 |
| 6 / 7 | Wi-Fi / MQTT recovery attempted | 0 |
| 8 | Offline restart | 0 |
| 9 | Commanded restart | 0 |
| 10 | Wi-Fi rollback restart | 0 |
| 11 / 12 | OTA rollback / OTA restart | 0 |

The optional v1 field `reset_reasons` contains up to four ESP-IDF boot
reasons, newest first. The first is for the response boot_id. Network
events never advance this history. A cold boot or invalid retained state
starts a new history with the current reason. Older builds omit this field.
The RTC layout version changed, so the first boot after this upgrade also
starts a new history. No restart timestamp is inferred from this field.

Only the latest 12 events are retained in RTC memory. Software resets normally
preserve this region. A power-on reset, a brownout or an invalid ring discards
it. This is a bounded diagnostic history, without flash writes, memory dumps,
credentials or program contents. To investigate a stall record the broker time
and last camera event separately. A gap without any logged event is inconclusive.

The v1 ring uses 116 bytes of RTC memory. The command handler takes a
116-byte snapshot and uses a 512-byte output buffer on the stack. The longest
v1 payload is 398 bytes plus a terminator. This excludes stack frames, the
MQTT client's QoS 1 outbox and network allocations. Query on demand. Before
rollout measure minimum free heap, task stack high-water mark and outstanding
MQTT messages during reconnects on each target.
