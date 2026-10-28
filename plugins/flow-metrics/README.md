# MQTT flow metrics

An optional loadable plugin for MQTT-level observability. Payloads are opaque:
there are no tag-record counts, source watermarks or application-processing claims.
Existing broker $SYS topics remain unchanged; global ACK/ping topics are additive.

## Build and compatibility

The plugin builds by default with CMake (`WITH_PLUGIN_FLOW_METRICS=ON`) and with
the Make build. It requires the existing cJSON dependency and bundled uthash (or
an installed uthash header when bundled dependencies are disabled).

The broker changes in this release are required. This is not a binary-only plugin
for unmodified upstream Mosquitto. For an upgrade, port the small packet-event and
client-snapshot hooks, rebuild the broker and plugin together, and run regression
tests. The plugin uses public headers only; it does not depend on private broker
structures. Existing plugin event numbers and structures are unchanged.

`MOSQ_EVT_PACKET=32` and `MOSQ_PACKET_EVENT_VERSION=1` are local extension API
identifiers, not upstream allocations. Check for collisions on every upgrade.
Packet callbacks are observational: return values do not accept/reject traffic.
Callbacks must not mutate event data, change client state or re-enter packet I/O.
Snapshot and pending-message queries are broker-thread-only APIs.

## Enable

Add this to the broker configuration, adjusting the library path:

```conf
global_plugin /usr/lib/mosquitto_flow_metrics.so
plugin_opt_interval_seconds 10
plugin_opt_ack_timeout_seconds 60
plugin_opt_backlog_age_seconds 300
plugin_opt_max_clients 1000
plugin_opt_history_seconds 3600
```

On Windows use the built `mosquitto_flow_metrics.dll` path. Install its normal
runtime dependencies alongside the broker. The plugin supplies no authentication
or ACL decisions: retain the deployment's existing security configuration.

All options are positive integers up to 1000000. Unknown options fail startup.
`global_plugin` gives broker-wide coverage, including multiple listeners. Loading
it per listener limits event coverage to those listeners; use one global instance
for the common contract. Do not load multiple copies for the same namespace.

Subscribe explicitly to `$SYS/broker/extended/v1/#`; MQTT `#` does not match `$SYS`.
Limit these topics to operations users using broker ACLs: snapshots expose client
identifiers and activity. Do not enable debug logging for sustained high-volume
production traffic unless investigating a problem.

## Topics and representation

| Topic | Payload |
| --- | --- |
| `$SYS/broker/extended/v1/snapshot` | Broker/plugin availability, run ID, timestamp, tracking coverage and publication failures |
| `$SYS/broker/extended/v1/clients/<id>/snapshot` | Per-client connectivity, MQTT activity, delivery and queue snapshot |
| `$SYS/broker/packets/{puback,pubrec,pubrel,pubcomp,pingreq,pingresp}/{received,sent}` | Built-in global packet counters; published according to `sys_interval` |

Plugin snapshots are retained QoS 0 JSON. Delivery of a monitoring snapshot is not
guaranteed; use its timestamp to reject stale data. `available=true` means the
plugin was running at the snapshot time, not that it is still running now. Treat
missing/frozen snapshots as unavailable after an operational timeout, normally
at least three publication intervals. A retained snapshot can survive a crash.

The topic ID percent-encodes UTF-8 bytes except ASCII letters, digits, `-`, `_`,
and `.`. Thus `/`, `+`, `#`, and `%` are encoded and mappings cannot collide.
The original client ID is present in `client_id`. Excessively long IDs that cannot
fit the bounded encoded topic are untracked, not silently truncated.

Counters and integer gauges are decimal JSON strings, preserving 64-bit precision.
Timestamps, rates and latency values are JSON numbers. Timestamps use Unix seconds;
latency and rate intervals use the broker's monotonic clock where available.
`schema_version=1` defines this payload contract. Additive fields can be introduced
without changing the topic version; incompatible semantics require a new version.

## Per-client fields

Directions are always relative to the broker: received is client-to-broker, sent
is broker-to-client. One client may be both publisher and subscriber.

| Field | Meaning |
| --- | --- |
| `connected`, `connections`, `disconnections`, `last_disconnect_reason`, `keepalive_timeouts` | MQTT connection state/activity; counters include reconnects within this tracked history |
| `keepalive_seconds`, `subscriptions` | Client keepalive and current subscription count, not a guarantee of matching traffic |
| `packets_received`, `packets_sent` | Counts by packet type, including monitoring traffic, duplicates and received packets rejected by protocol handling |
| `packet_bytes_received`, `packet_bytes_sent` | Complete MQTT packet bytes, excluding TCP/TLS/WebSocket framing |
| `data_publish_received`, `data_publish_sent` | PUBLISH packet counts by `qos0`, `qos1`, `qos2`, excluding `$SYS` traffic; retransmissions count again |
| `data_dup_received`, `data_dup_sent` | Data PUBLISH packets with MQTT DUP set, not unique application duplicates |
| `ingress_accepted_qos1` | Non-error PUBACKs fully written by broker, excluding identifiable `$SYS` ACKs; not proof the publisher received them |
| `delivery_confirmed_qos1`, `delivery_confirmed_qos2` | Successful matched subscriber PUBACK / PUBCOMP observed by broker |
| `negative_acks_received`, `negative_acks_sent` | Identifiable non-monitoring PUBACK/PUBREC/PUBREL/PUBCOMP packets with reason code >= 0x80 |
| `unmatched_acks` | Incoming PUBACK/PUBREC/PUBCOMP without an appropriate matching inflight transaction |
| `packet_processing_errors` | Received complete packets whose MQTT handler returned an error; not necessarily lost PUBLISH messages |
| `queued_messages`, `queued_payload_bytes`, `inflight_messages` | Current outgoing broker message state, excluding `$SYS/` messages; inflight includes work not yet written |
| `outgoing_packets`, `outgoing_packet_bytes` | Current socket-output queue, including all packet types and monitoring traffic; also exposes QoS 0 buildup |
| `dropped_messages`, `expired_messages` | Broker client-context counters for queue-limit drops and outgoing message expiry, respectively; may reset when that context is replaced |
| `oldest_queued_age_seconds`, `queue_age_unknown_messages` | Maximum known queued message residence age and number with unknown age after restore |
| `tracked_unacknowledged_messages`, `oldest_unacknowledged_age_seconds` | Outstanding QoS 1/2 sends observed since connection; removed/expired messages are pruned |
| `ack_latency_samples`, `ack_latency_mean_ms`, `ack_latency_max_ms` | Successful QoS 1/2 completion latency since first observed PUBLISH write in this connection; unknown-start transactions have no sample |
| `publish_received_per_second`, `publish_sent_per_second`, `rate_available` | PUBLISH rate since previous snapshot; first sample is unavailable |
| `last_packet_received_timestamp`, `last_packet_sent_timestamp` | Latest complete packet activity; can include monitoring traffic |
| `last_publish_received_timestamp`, `last_publish_sent_timestamp`, `last_matched_ack_timestamp` | Latest non-monitoring data/ACK activity; zero means not observed |

The broker counts actual MQTT sends, not subscription matches. Fan-out means one
publisher message can produce several subscriber deliveries. Shared subscriptions,
retained delivery, different QoS levels and retransmissions also prevent naive
comparison of ingress and egress totals. QoS 0 has no receipt acknowledgement.
Counts provide operational accounting, not an exactly-once reconciliation ledger.

## State and restart semantics

`state` is one of `disconnected`, `ack_stalled`, `backlog_aged`, `backlogged`,
`flowing`, or `idle`, in that priority order. ACK age and backlog age use the
configured thresholds. `flowing` means a non-monitoring PUBLISH was observed in
the last two publication intervals. `idle` is not an error: a connected client
need not publish. PINGREQ/PINGRESP and keepalive timeouts expose liveness separately.
Keepalive zero disables the periodic keepalive requirement.

Broker-run IDs change on plugin initialization. Plugin counters are in memory,
reset on broker/plugin restart, and accumulate across reconnects while a client
history is retained. Queue/drop/expiry snapshots belong to the broker's client
context. Do not calculate deltas across run IDs or replaced client contexts.
Unknown pre-restart queue ages are explicitly reported rather than inferred.

Existing sessions, including restored offline sessions, are discovered before
each snapshot so a pending persistent queue does not require a fresh connection
to become visible. Connection counters only count events actually observed.

Disconnected history is retained for `history_seconds` and then removed only if
the broker no longer holds that client session. Its retained topic is cleared.
The `max_clients` cap includes retained histories. At capacity, new clients are
not tracked; `untracked_events` makes this loss of coverage visible. Publication
errors increment `snapshot_publish_failures`. A nonzero value is an observability
warning, not evidence that MQTT application traffic was dropped.

## Tests

Enable `WITH_FLOW_METRICS_TESTS=ON` to build `test_flow_metrics`, a standalone C
regression executable. It uses mocked broker APIs and the real plugin/cJSON code.
Run the executable or the registered `flow-metrics` CMake test. It checks encoding,
QoS 0/1/2, negative and unmatched ACKs, DUPs, monitoring exclusion, pending-message
pruning, queue health, keepalive timeout and counter serialization.

The live broker regression is `test/broker/09-plugin-flow-metrics.py`. Pass the
broker executable and plugin library paths. It starts/stops a temporary broker,
uses the existing MQTT test helpers, and checks actual QoS 1 ingress/egress, ACKs,
ping/pong, monitoring-traffic exclusion, and the global PUBACK topic.