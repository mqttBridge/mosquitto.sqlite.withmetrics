#!/usr/bin/env python3

import json
import logging
from pathlib import Path
import socket
import sys
import tempfile
import time

from mosq_test_helper import mosq_test


logger = logging.getLogger("flow-metrics-test")


def connect_client(client_id, port):
    logger.debug("Connecting client=%s port=%s", client_id, port)
    return mosq_test.do_client_connect(
        mosq_test.gen_connect(client_id), mosq_test.gen_connack(rc=0), port=port
    )


def subscribe(client, topic, qos):
    logger.debug("Subscribing topic=%s qos=%s", topic, qos)
    mosq_test.do_send_receive(
        client, mosq_test.gen_subscribe(1, topic, qos),
        mosq_test.gen_suback(1, qos), "flow metrics suback"
    )


def run_test(broker_path, plugin_path):
    logger.debug("Starting broker=%s plugin=%s", broker_path, plugin_path)
    port = mosq_test.get_port()
    clients = []
    broker = None
    with tempfile.TemporaryDirectory(prefix="mosquitto-flow-") as temporary:
        config = Path(temporary) / "flow.conf"
        log_path = Path(temporary) / "broker.log"
        config.write_text(
            f"listener {port} 127.0.0.1\n"
            "allow_anonymous true\npersistence false\nsys_interval 1\n"
            f"log_dest file {log_path.as_posix()}\nlog_type all\n"
            f"global_plugin {Path(plugin_path).resolve().as_posix()}\n"
            "plugin_opt_interval_seconds 1\n"
            "plugin_opt_ack_timeout_seconds 2\n",
            encoding="ascii",
        )
        try:
            broker = mosq_test.start_broker(
                str(config), cmd=[str(Path(broker_path).resolve()), "-c", str(config)],
                port=port,
            )
            monitor = connect_client("flow-monitor", port)
            clients.append(monitor)
            subscribe(monitor, "$SYS/broker/extended/v1/clients/+/snapshot", 0)
            subscriber_id = "flow/router+%#"
            subscriber = connect_client(subscriber_id, port)
            clients.append(subscriber)
            subscribe(subscriber, "flow/data", 1)
            publisher = connect_client("flow-adapter", port)
            clients.append(publisher)
            mosq_test.do_send_receive(
                publisher, mosq_test.gen_publish("flow/data", qos=1, mid=7, payload="telemetry"),
                mosq_test.gen_puback(7), "publisher PUBACK",
            )
            mosq_test.expect_packet(
                subscriber, "subscriber PUBLISH",
                mosq_test.gen_publish("flow/data", qos=1, mid=1, payload="telemetry"),
            )
            subscriber.sendall(mosq_test.gen_puback(1))
            mosq_test.do_send_receive(
                subscriber, mosq_test.gen_pingreq(), mosq_test.gen_pingresp(), "subscriber ping"
            )
            snapshots = {}
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline:
                monitor.settimeout(max(0.1, deadline-time.monotonic()))
                snapshot = json.loads(mosq_test.read_publish(monitor))
                snapshots[snapshot["client_id"]] = snapshot
                router = snapshots.get(subscriber_id, {})
                adapter = snapshots.get("flow-adapter", {})
                if router.get("delivery_confirmed_qos1") == "1" and adapter.get("ingress_accepted_qos1") == "1":
                    break
            else:
                raise AssertionError(f"Expected delivery snapshots not observed: {snapshots}")
            assert router["data_publish_sent"]["qos1"] == "1", router
            assert router["packets_received"]["puback"] == "1", router
            assert router["packets_received"]["pingreq"] == "1", router
            assert router["packets_sent"]["pingresp"] == "1", router
            assert router["tracked_unacknowledged_messages"] == "0", router
            assert router["ack_latency_samples"] == "1", router
            assert adapter["data_publish_received"]["qos1"] == "1", adapter
            assert adapter["packets_sent"]["puback"] == "1", adapter
            assert router["broker_run_id"] == adapter["broker_run_id"]
            assert snapshots["flow-monitor"]["data_publish_sent"]["qos0"] == "0"

            global_monitor = connect_client("flow-global-monitor", port)
            clients.append(global_monitor)
            subscribe(global_monitor, "$SYS/broker/packets/puback/received", 0)
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline:
                global_monitor.settimeout(max(0.1, deadline-time.monotonic()))
                if int(mosq_test.read_publish(global_monitor)) >= 1:
                    break
            else:
                raise AssertionError("Global PUBACK counter did not advance")
            print("flow-metrics integration: QoS1 ingress/egress, ACKs, ping, SYS exclusion and global counters passed")
        finally:
            if sys.exc_info()[0] is not None and log_path.exists():
                print(log_path.read_text(encoding="utf-8", errors="replace")[-12000:])
            for client in clients:
                client.close()
            if broker is not None:
                broker.terminate()
                _, error_output = broker.communicate(timeout=10)
                if error_output:
                    logger.debug("Broker log: %s", error_output.decode("utf-8", errors="replace"))


if __name__ == "__main__":
    logging.basicConfig(level=logging.INFO)
    if len(sys.argv) != 3:
        raise SystemExit("Usage: 09-plugin-flow-metrics.py <broker executable> <flow metrics plugin>")
    run_test(sys.argv[1], sys.argv[2])