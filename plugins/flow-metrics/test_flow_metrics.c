#include <assert.h>
#include <stdarg.h>

#include "flow_metrics.c"

struct mosquitto {
	const char *id;
	bool pending;
};

static struct mosquitto test_client = {"router/site+1#%", true};
static cJSON *last_client_snapshot;
static unsigned int registered_callbacks;
static time_t clock_seconds = 100;
static bool fail_next_allocation;

void mosquitto_log_printf(int level, const char *format, ...)
{
	UNUSED(level);
	UNUSED(format);
}

void *mosquitto_calloc(size_t count, size_t size) { return calloc(count, size); }
void *mosquitto_malloc(size_t size)
{
	if(fail_next_allocation){
		fail_next_allocation = false;
		return NULL;
	}
	return malloc(size);
}
void mosquitto_free(void *memory) { free(memory); }
char *mosquitto_strdup(const char *text)
{
	char *copy = malloc(strlen(text)+1);
	assert(copy);
	memcpy(copy, text, strlen(text)+1);
	return copy;
}

void mosquitto_time_ns(time_t *seconds, long *nanoseconds)
{
	*seconds = clock_seconds;
	*nanoseconds = 0;
}

const char *mosquitto_client_id(const struct mosquitto *client) { return client ? client->id : NULL; }
int mosquitto_client_keepalive(const struct mosquitto *client) { UNUSED(client); return 30; }
int mosquitto_client_sub_count(const struct mosquitto *client) { UNUSED(client); return 1; }
struct mosquitto *mosquitto_client(const char *id) { return !strcmp(id, test_client.id) ? &test_client : NULL; }
int mosquitto_apply_on_all_clients(int (*callback)(const struct mosquitto *, void *), void *userdata)
{
	return callback(&test_client, userdata);
}
bool mosquitto_client_message_pending(struct mosquitto *client, uint16_t mid)
{
	UNUSED(mid);
	return client && client->pending;
}

int mosquitto_client_flow_snapshot(struct mosquitto *client, struct mosquitto_client_flow_snapshot *snapshot)
{
	assert(client);
	assert(snapshot->version == MOSQ_PACKET_EVENT_VERSION);
	snapshot->connected = true;
	return MOSQ_ERR_SUCCESS;
}

int mosquitto_plugin_set_info(mosquitto_plugin_id_t *identifier, const char *name, const char *version)
{
	UNUSED(identifier);
	assert(!strcmp(name, "flow-metrics"));
	assert(!strcmp(version, FLOW_VERSION));
	return MOSQ_ERR_SUCCESS;
}

int mosquitto_callback_register(mosquitto_plugin_id_t *identifier, int event, MOSQ_FUNC_generic_callback callback,
		const void *event_data, void *userdata)
{
	UNUSED(identifier);
	UNUSED(event);
	UNUSED(callback);
	UNUSED(event_data);
	UNUSED(userdata);
	registered_callbacks++;
	return MOSQ_ERR_SUCCESS;
}

int mosquitto_callback_unregister(mosquitto_plugin_id_t *identifier, int event, MOSQ_FUNC_generic_callback callback,
		const void *event_data)
{
	UNUSED(identifier);
	UNUSED(event);
	UNUSED(callback);
	UNUSED(event_data);
	registered_callbacks--;
	return MOSQ_ERR_SUCCESS;
}

int mosquitto_broker_publish_copy(const char *id, const char *topic, int length, const void *payload,
		int qos, bool retain, mosquitto_property *properties)
{
	UNUSED(id);
	UNUSED(properties);
	assert(qos == 0);
	assert(retain);
	if(strstr(topic, "/clients/") && length){
		cJSON_Delete(last_client_snapshot);
		last_client_snapshot = cJSON_ParseWithLength(payload, (size_t)length);
		assert(last_client_snapshot);
	}
	return MOSQ_ERR_SUCCESS;
}

static void emit_packet(struct flow_metrics *metrics, uint8_t command, uint16_t mid, bool outgoing,
		bool matched, uint8_t reason, bool observability)
{
	struct mosquitto_evt_packet packet = {0};
	packet.version = MOSQ_PACKET_EVENT_VERSION;
	packet.client = &test_client;
	packet.command = command;
	packet.packet_id = mid;
	packet.packet_bytes = 12;
	packet.outgoing = outgoing;
	packet.matched = matched;
	packet.reason_code = reason;
	packet.observability = observability;
	assert(flow_callback(MOSQ_EVT_PACKET, &packet, metrics) == MOSQ_ERR_SUCCESS);
}

static void expect_counter(const char *name, const char *value)
{
	cJSON *counter = cJSON_GetObjectItemCaseSensitive(last_client_snapshot, name);
	assert(cJSON_IsString(counter));
	assert(!strcmp(counter->valuestring, value));
}

int main(void)
{
	void *userdata = NULL;
	struct flow_metrics *metrics;
	struct flow_client *client;
	struct mosquitto_evt_connect connected = {0};
	struct mosquitto_evt_disconnect disconnected = {0};
	struct mosquitto_opt invalid = {"interval_seconds", "0"};
	struct mosquitto second_client = {"second-client", false};
	struct mosquitto_evt_tick tick = {0};
	char *topic;
	int versions[] = {4, 5};

	assert(mosquitto_plugin_version(2, versions) == 5);
	assert(mosquitto_plugin_version(1, versions) == -1);
	assert(mosquitto_plugin_init(NULL, &userdata, &invalid, 1) == MOSQ_ERR_INVAL);
	assert(mosquitto_plugin_init(NULL, &userdata, NULL, 0) == MOSQ_ERR_SUCCESS);
	assert(registered_callbacks == 4);
	metrics = userdata;
	connected.client = &test_client;
	assert(flow_callback(MOSQ_EVT_CONNECT, &connected, metrics) == MOSQ_ERR_SUCCESS);
	client = metrics->clients;
	assert(client);
	assert(!strcmp(client->topic, FLOW_PREFIX "/clients/router%2Fsite%2B1%23%25/snapshot"));
	topic = client_topic("router%2Fsite");
	assert(strstr(topic, "router%252Fsite"));
	mosquitto_free(topic);

	emit_packet(metrics, CMD_PUBLISH | 2, 1, false, false, 0, false);
	emit_packet(metrics, CMD_PUBACK, 1, true, false, 0, false);
	emit_packet(metrics, CMD_PINGREQ, 0, false, false, 0, false);
	emit_packet(metrics, CMD_PINGRESP, 0, true, false, 0, false);
	emit_packet(metrics, CMD_PUBLISH | 2, 10, true, false, 0, false);
	clock_seconds++;
	emit_packet(metrics, CMD_PUBLISH | 2 | 8, 10, true, false, 0, false);
	assert(HASH_COUNT(client->pending) == 1);
	emit_packet(metrics, CMD_PUBACK, 99, false, false, 0, false);
	assert(client->confirmed_qos1 == 0);
	emit_packet(metrics, CMD_PUBACK, 10, false, true, 0, false);
	assert(client->confirmed_qos1 == 1);
	assert(client->latency_samples == 1);
	assert(client->latency_max_ms == 1000.0);
	assert(!client->pending);
	emit_packet(metrics, CMD_PUBLISH | 2, 11, true, false, 0, false);
	emit_packet(metrics, CMD_PUBACK, 11, false, true, MQTT_RC_NOT_AUTHORIZED, false);
	assert(client->confirmed_qos1 == 1);
	assert(client->negative_acks[0] == 1);
	assert(!client->pending);
	emit_packet(metrics, CMD_PUBLISH | 4, 12, true, false, 0, false);
	emit_packet(metrics, CMD_PUBREC, 12, false, true, 0, false);
	assert(client->confirmed_qos2 == 0);
	assert(HASH_COUNT(client->pending) == 1);
	emit_packet(metrics, CMD_PUBCOMP, 12, false, true, 0, false);
	assert(client->confirmed_qos2 == 1);
	assert(!client->pending);
	emit_packet(metrics, CMD_PUBLISH | 2, 13, true, false, 0, true);
	emit_packet(metrics, CMD_PUBACK, 13, false, true, 0, true);
	assert(client->confirmed_qos1 == 1);
	assert(!client->pending);
	emit_packet(metrics, CMD_PUBLISH, 0, true, false, 0, false);
	assert(!client->pending);

	client->snapshot.queued_messages = 2;
	client->snapshot.oldest_queued_age_seconds = 400;
	publish_client(metrics, client, clock_seconds);
	expect_counter("delivery_confirmed_qos1", "1");
	expect_counter("delivery_confirmed_qos2", "1");
	expect_counter("ingress_accepted_qos1", "1");
	expect_counter("data_dup_sent", "1");
	expect_counter("unmatched_acks", "1");
	assert(!strcmp(cJSON_GetObjectItem(last_client_snapshot, "state")->valuestring, "backlog_aged"));
	assert(!cJSON_IsTrue(cJSON_GetObjectItem(last_client_snapshot, "rate_available")));

	client->snapshot.queued_messages = 0;
	emit_packet(metrics, CMD_PUBLISH | 2, 14, true, false, 0, false);
	clock_seconds += 61;
	publish_client(metrics, client, clock_seconds);
	assert(!strcmp(cJSON_GetObjectItem(last_client_snapshot, "state")->valuestring, "ack_stalled"));
	test_client.pending = false;
	publish_client(metrics, client, clock_seconds);
	assert(!client->pending);
	expect_counter("tracked_unacknowledged_messages", "0");
	assert(cJSON_IsTrue(cJSON_GetObjectItem(last_client_snapshot, "rate_available")) == 0);

	disconnected.client = &test_client;
	disconnected.reason = MOSQ_ERR_KEEPALIVE;
	assert(flow_callback(MOSQ_EVT_DISCONNECT, &disconnected, metrics) == MOSQ_ERR_SUCCESS);
	assert(client->keepalive_timeouts == 1);
	assert(!client->connected);
	assert(client->packets[0][12] == 1);
	assert(client->packets[1][13] == 1);
	metrics->max_clients = 1;
	assert(get_client(metrics, &second_client) == NULL);
	assert(metrics->untracked_events == 1);
	fail_next_allocation = true;
	emit_packet(metrics, CMD_PUBLISH | 2, 20, true, false, 0, false);
	assert(!client->pending);
	assert(metrics->untracked_events == 2);
	client->connections = UINT64_MAX;
	tick.now_s = clock_seconds;
	assert(flow_callback(MOSQ_EVT_TICK, &tick, metrics) == MOSQ_ERR_SUCCESS);
	expect_counter("connections", "18446744073709551615");
	assert(mosquitto_plugin_cleanup(metrics, NULL, 0) == MOSQ_ERR_SUCCESS);
	assert(registered_callbacks == 0);
	cJSON_Delete(last_client_snapshot);
	puts("flow-metrics: all assertions passed");
	return 0;
}