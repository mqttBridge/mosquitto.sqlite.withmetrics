#include "config.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <cjson/cJSON.h>

#include "mosquitto.h"
#define HASH_NONFATAL_OOM 1
#define uthash_nonfatal_oom(object) flow_hash_oom(object)
#include "uthash.h"

#define FLOW_PREFIX "$SYS/broker/extended/v1"
#define FLOW_VERSION "1.0.0"

struct flow_pending {
	uint16_t mid;
	time_t sent_s;
	long sent_ns;
	UT_hash_handle hh;
};

struct flow_client {
	char *id;
	char *topic;
	bool connected;
	int disconnect_reason;
	int keepalive;
	int subscriptions;
	uint64_t connections;
	uint64_t disconnections;
	uint64_t keepalive_timeouts;
	uint64_t packets[2][16];
	uint64_t bytes[2];
	uint64_t publishes[2][3];
	uint64_t duplicates[2];
	uint64_t confirmed_qos1;
	uint64_t confirmed_qos2;
	uint64_t negative_acks[2];
	uint64_t unmatched_acks;
	uint64_t ingress_qos1_accepted;
	uint64_t processing_errors;
	uint64_t latency_samples;
	double latency_total_ms;
	double latency_max_ms;
	time_t last_packet[2];
	time_t last_publish[2];
	time_t last_ack;
	time_t disconnected_s;
	uint64_t previous_publishes[2];
	time_t sample_s;
	struct mosquitto_client_flow_snapshot snapshot;
	struct flow_pending *pending;
	UT_hash_handle hh;
};

struct flow_metrics {
	mosquitto_plugin_id_t *identifier;
	struct flow_client *clients;
	unsigned int interval;
	unsigned int ack_timeout;
	unsigned int backlog_age;
	unsigned int max_clients;
	unsigned int history_seconds;
	uint64_t untracked_events;
	uint64_t publish_failures;
	time_t next_publish_s;
	char run_id[96];
};

static const char *packet_names[16] = {
	"reserved", "connect", "connack", "publish", "puback", "pubrec", "pubrel", "pubcomp",
	"subscribe", "suback", "unsubscribe", "unsuback", "pingreq", "pingresp", "disconnect", "auth"
};

static const int flow_events[] = {MOSQ_EVT_PACKET, MOSQ_EVT_CONNECT, MOSQ_EVT_DISCONNECT, MOSQ_EVT_TICK};

static bool hash_allocation_failed;

static void flow_hash_oom(void *object)
{
	hash_allocation_failed = true;
	mosquitto_log_printf(MOSQ_LOG_ERR, "Flow hash allocation failed object=%p; MQTT processing continues", object);
}

static void add_counter(cJSON *object, const char *name, uint64_t value)
{
	char text[32];
	snprintf(text, sizeof(text), "%" PRIu64, value);
	cJSON_AddStringToObject(object, name, text);
	mosquitto_log_printf(MOSQ_LOG_DEBUG, "Flow counter name=%s value=%s", name, text);
}

static void clear_pending(struct flow_client *client)
{
	struct flow_pending *pending, *next;
	mosquitto_log_printf(MOSQ_LOG_DEBUG, "Flow clear pending client=%s count=%u", client->id, HASH_COUNT(client->pending));
	HASH_ITER(hh, client->pending, pending, next){
		HASH_DEL(client->pending, pending);
		mosquitto_free(pending);
	}
}

static char *client_topic(const char *id)
{
	static const char hex[] = "0123456789ABCDEF";
	size_t length = strlen(id);
	size_t prefix_length = strlen(FLOW_PREFIX "/clients/");
	char *topic, *cursor;
	if(length > (65535U - prefix_length - strlen("/snapshot")) / 3U){
		mosquitto_log_printf(MOSQ_LOG_WARNING, "Flow client ID cannot fit encoded MQTT topic bytes=%zu", length);
		return NULL;
	}
	topic = mosquitto_malloc(prefix_length + length*3U + sizeof("/snapshot"));
	if(!topic){
		mosquitto_log_printf(MOSQ_LOG_ERR, "Flow topic allocation failed bytes=%zu", length);
		return NULL;
	}
	memcpy(topic, FLOW_PREFIX "/clients/", prefix_length);
	cursor = topic + prefix_length;
	for(size_t index=0; index<length; index++){
		unsigned char byte = (unsigned char)id[index];
		if((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z')
				|| (byte >= '0' && byte <= '9') || byte == '-' || byte == '_' || byte == '.'){
			*cursor++ = (char)byte;
		}else{
			*cursor++ = '%';
			*cursor++ = hex[byte >> 4];
			*cursor++ = hex[byte & 15];
		}
	}
	memcpy(cursor, "/snapshot", sizeof("/snapshot"));
	mosquitto_log_printf(MOSQ_LOG_DEBUG, "Flow topic created client=%s topic=%s", id, topic);
	return topic;
}

static struct flow_client *get_client(struct flow_metrics *metrics, const struct mosquitto *context)
{
	const char *id = mosquitto_client_id(context);
	struct flow_client *client;
	if(!id || !id[0]){
		mosquitto_log_printf(MOSQ_LOG_DEBUG, "Flow packet has no assigned client ID context=%p", (void *)context);
		return NULL;
	}
	HASH_FIND_STR(metrics->clients, id, client);
	if(client){
		return client;
	}
	if(HASH_COUNT(metrics->clients) >= metrics->max_clients){
		metrics->untracked_events++;
		mosquitto_log_printf(MOSQ_LOG_DEBUG, "Flow tracking capacity reached client=%s limit=%u", id, metrics->max_clients);
		return NULL;
	}
	client = mosquitto_calloc(1, sizeof(*client));
	if(!client){
		metrics->untracked_events++;
		mosquitto_log_printf(MOSQ_LOG_ERR, "Flow client allocation failed client=%s", id);
		return NULL;
	}
	client->id = mosquitto_strdup(id);
	client->topic = client_topic(id);
	if(!client->id || !client->topic){
		mosquitto_free(client->id);
		mosquitto_free(client->topic);
		mosquitto_free(client);
		metrics->untracked_events++;
		return NULL;
	}
	client->connected = false;
	client->keepalive = mosquitto_client_keepalive(context);
	client->snapshot.version = MOSQ_PACKET_EVENT_VERSION;
	hash_allocation_failed = false;
	HASH_ADD_KEYPTR(hh, metrics->clients, client->id, strlen(client->id), client);
	if(hash_allocation_failed){
		metrics->untracked_events++;
		mosquitto_free(client->id);
		mosquitto_free(client->topic);
		mosquitto_free(client);
		return NULL;
	}
	mosquitto_log_printf(MOSQ_LOG_DEBUG, "Flow client tracked client=%s count=%u", id, HASH_COUNT(metrics->clients));
	return client;
}

static void track_publish(struct flow_metrics *metrics, struct flow_client *client, const struct mosquitto_evt_packet *packet)
{
	unsigned int direction = packet->outgoing ? 1U : 0U;
	unsigned int qos = (packet->command >> 1) & 3U;
	struct flow_pending *pending;
	if(packet->observability || qos > 2){
		mosquitto_log_printf(MOSQ_LOG_DEBUG, "Flow publish excluded client=%s sys=%d qos=%u", client->id, packet->observability, qos);
		return;
	}
	client->publishes[direction][qos]++;
	client->last_publish[direction] = time(NULL);
	if(packet->command & 8){
		client->duplicates[direction]++;
	}
	if(!packet->outgoing || qos == 0 || !packet->packet_id){
		return;
	}
	HASH_FIND(hh, client->pending, &packet->packet_id, sizeof(packet->packet_id), pending);
	if(!pending){
		pending = mosquitto_calloc(1, sizeof(*pending));
		if(!pending){
			metrics->untracked_events++;
			mosquitto_log_printf(MOSQ_LOG_ERR, "Flow pending allocation failed client=%s mid=%u", client->id, packet->packet_id);
			return;
		}
		pending->mid = packet->packet_id;
		mosquitto_time_ns(&pending->sent_s, &pending->sent_ns);
		hash_allocation_failed = false;
		HASH_ADD(hh, client->pending, mid, sizeof(pending->mid), pending);
		if(hash_allocation_failed){
			metrics->untracked_events++;
			mosquitto_free(pending);
			return;
		}
	}
	mosquitto_log_printf(MOSQ_LOG_DEBUG, "Flow publish client=%s outgoing=%d qos=%u mid=%u dup=%d pending=%u",
			client->id, packet->outgoing, qos, packet->packet_id, (packet->command & 8) != 0, HASH_COUNT(client->pending));
}

static void track_ack(struct flow_client *client, const struct mosquitto_evt_packet *packet)
{
	struct flow_pending *pending;
	unsigned int type = packet->command >> 4;
	bool failed = packet->reason_code >= 0x80;
	time_t now_s;
	long now_ns;
	if(packet->observability){
		return;
	}
	if(failed){
		client->negative_acks[packet->outgoing ? 1 : 0]++;
	}
	if(packet->outgoing && type == 4 && !failed){
		client->ingress_qos1_accepted++;
	}
	if(packet->outgoing || (type != 4 && type != 5 && type != 7)){
		return;
	}
	if(!packet->matched){
		client->unmatched_acks++;
		mosquitto_log_printf(MOSQ_LOG_DEBUG, "Flow unmatched ack client=%s mid=%u type=%u", client->id, packet->packet_id, type);
		return;
	}
	client->last_ack = time(NULL);
	if(!failed && type == 4){
		client->confirmed_qos1++;
	}else if(!failed && type == 7){
		client->confirmed_qos2++;
	}
	HASH_FIND(hh, client->pending, &packet->packet_id, sizeof(packet->packet_id), pending);
	if(pending && (failed || type == 4 || type == 7)){
		mosquitto_time_ns(&now_s, &now_ns);
		if(!failed){
			double latency = difftime(now_s, pending->sent_s)*1000.0 + (double)(now_ns-pending->sent_ns)/1000000.0;
			client->latency_samples++;
			client->latency_total_ms += latency;
			if(latency > client->latency_max_ms){
				client->latency_max_ms = latency;
			}
		}
		HASH_DEL(client->pending, pending);
		mosquitto_free(pending);
	}
	mosquitto_log_printf(MOSQ_LOG_DEBUG, "Flow ack client=%s mid=%u type=%u failed=%d pending=%u",
			client->id, packet->packet_id, type, failed, HASH_COUNT(client->pending));
}

static int publish_json(struct flow_metrics *metrics, const char *topic, cJSON *object)
{
	char *payload;
	int result;
	if(!object){
		metrics->publish_failures++;
		mosquitto_log_printf(MOSQ_LOG_ERR, "Flow JSON allocation failed topic=%s", topic);
		return MOSQ_ERR_NOMEM;
	}
	payload = cJSON_PrintUnformatted(object);
	if(!payload){
		metrics->publish_failures++;
		mosquitto_log_printf(MOSQ_LOG_ERR, "Flow JSON serialization failed topic=%s", topic);
		return MOSQ_ERR_NOMEM;
	}
	result = mosquitto_broker_publish_copy(NULL, topic, (int)strlen(payload), payload, 0, true, NULL);
	cJSON_free(payload);
	if(result){
		metrics->publish_failures++;
	}
	mosquitto_log_printf(result ? MOSQ_LOG_WARNING : MOSQ_LOG_DEBUG, "Flow snapshot publish topic=%s result=%d", topic, result);
	return result;
}

static void publish_client(struct flow_metrics *metrics, struct flow_client *client, time_t now_s)
{
	cJSON *root = cJSON_CreateObject();
	cJSON *received, *sent, *qos_received, *qos_sent;
	struct flow_pending *pending, *next;
	struct mosquitto *context = mosquitto_client(client->id);
	uint64_t oldest_ack = 0;
	uint64_t received_total = 0, sent_total = 0;
	double elapsed = client->sample_s ? difftime(now_s, client->sample_s) : 0;
	const char *state;
	if(!root){
		metrics->publish_failures++;
		mosquitto_log_printf(MOSQ_LOG_ERR, "Flow client JSON allocation failed client=%s", client->id);
		return;
	}
	if(context){
		client->snapshot.version = MOSQ_PACKET_EVENT_VERSION;
		mosquitto_client_flow_snapshot(context, &client->snapshot);
		client->subscriptions = mosquitto_client_sub_count(context);
		client->connected = client->snapshot.connected;
	}else{
		memset(&client->snapshot, 0, sizeof(client->snapshot));
		client->snapshot.version = MOSQ_PACKET_EVENT_VERSION;
		client->connected = false;
	}
	if(!client->connected && !client->disconnected_s){
		client->disconnected_s = now_s;
	}
	HASH_ITER(hh, client->pending, pending, next){
		if(!mosquitto_client_message_pending(context, pending->mid)){
			mosquitto_log_printf(MOSQ_LOG_DEBUG, "Flow prune removed message client=%s mid=%u", client->id, pending->mid);
			HASH_DEL(client->pending, pending);
			mosquitto_free(pending);
			continue;
		}
		uint64_t age = now_s > pending->sent_s ? (uint64_t)(now_s-pending->sent_s) : 0;
		if(age > oldest_ack){
			oldest_ack = age;
		}
	}
	state = !client->connected ? "disconnected"
			: oldest_ack >= metrics->ack_timeout && client->pending ? "ack_stalled"
			: client->snapshot.queued_messages && client->snapshot.oldest_queued_age_seconds >= metrics->backlog_age ? "backlog_aged"
			: client->snapshot.queued_messages ? "backlogged"
			: (client->last_publish[0] && difftime(time(NULL), client->last_publish[0]) <= (double)metrics->interval*2.0)
				|| (client->last_publish[1] && difftime(time(NULL), client->last_publish[1]) <= (double)metrics->interval*2.0) ? "flowing"
			: "idle";
	cJSON_AddNumberToObject(root, "schema_version", 1);
	cJSON_AddStringToObject(root, "broker_run_id", metrics->run_id);
	cJSON_AddNumberToObject(root, "snapshot_timestamp", (double)time(NULL));
	cJSON_AddStringToObject(root, "client_id", client->id);
	cJSON_AddStringToObject(root, "state", state);
	cJSON_AddBoolToObject(root, "connected", client->connected);
	cJSON_AddNumberToObject(root, "keepalive_seconds", client->keepalive);
	cJSON_AddNumberToObject(root, "subscriptions", client->subscriptions);
	cJSON_AddNumberToObject(root, "last_disconnect_reason", client->disconnect_reason);
	add_counter(root, "connections", client->connections);
	add_counter(root, "disconnections", client->disconnections);
	add_counter(root, "keepalive_timeouts", client->keepalive_timeouts);
	received = cJSON_AddObjectToObject(root, "packets_received");
	sent = cJSON_AddObjectToObject(root, "packets_sent");
	for(unsigned int index=1; index<16; index++){
		add_counter(received, packet_names[index], client->packets[0][index]);
		add_counter(sent, packet_names[index], client->packets[1][index]);
	}
	qos_received = cJSON_AddObjectToObject(root, "data_publish_received");
	qos_sent = cJSON_AddObjectToObject(root, "data_publish_sent");
	for(unsigned int qos=0; qos<3; qos++){
		char name[8];
		snprintf(name, sizeof(name), "qos%u", qos);
		add_counter(qos_received, name, client->publishes[0][qos]);
		add_counter(qos_sent, name, client->publishes[1][qos]);
		received_total += client->publishes[0][qos];
		sent_total += client->publishes[1][qos];
	}
	add_counter(root, "packet_bytes_received", client->bytes[0]);
	add_counter(root, "packet_bytes_sent", client->bytes[1]);
	add_counter(root, "data_dup_received", client->duplicates[0]);
	add_counter(root, "data_dup_sent", client->duplicates[1]);
	add_counter(root, "delivery_confirmed_qos1", client->confirmed_qos1);
	add_counter(root, "delivery_confirmed_qos2", client->confirmed_qos2);
	add_counter(root, "ingress_accepted_qos1", client->ingress_qos1_accepted);
	add_counter(root, "negative_acks_received", client->negative_acks[0]);
	add_counter(root, "negative_acks_sent", client->negative_acks[1]);
	add_counter(root, "unmatched_acks", client->unmatched_acks);
	add_counter(root, "packet_processing_errors", client->processing_errors);
	add_counter(root, "dropped_messages", client->snapshot.dropped_messages);
	add_counter(root, "expired_messages", client->snapshot.expired_messages);
	add_counter(root, "queued_messages", client->snapshot.queued_messages);
	add_counter(root, "queued_payload_bytes", client->snapshot.queued_bytes);
	add_counter(root, "inflight_messages", client->snapshot.inflight_messages);
	add_counter(root, "outgoing_packets", client->snapshot.outgoing_packets);
	add_counter(root, "outgoing_packet_bytes", client->snapshot.outgoing_packet_bytes);
	add_counter(root, "queue_age_unknown_messages", client->snapshot.queue_age_unknown);
	add_counter(root, "oldest_queued_age_seconds", client->snapshot.oldest_queued_age_seconds);
	add_counter(root, "tracked_unacknowledged_messages", HASH_COUNT(client->pending));
	add_counter(root, "oldest_unacknowledged_age_seconds", oldest_ack);
	add_counter(root, "ack_latency_samples", client->latency_samples);
	cJSON_AddNumberToObject(root, "ack_latency_mean_ms", client->latency_samples ? client->latency_total_ms/(double)client->latency_samples : 0);
	cJSON_AddNumberToObject(root, "ack_latency_max_ms", client->latency_max_ms);
	cJSON_AddBoolToObject(root, "rate_available", elapsed > 0);
	cJSON_AddNumberToObject(root, "publish_received_per_second", elapsed > 0 ? (double)(received_total-client->previous_publishes[0])/elapsed : 0);
	cJSON_AddNumberToObject(root, "publish_sent_per_second", elapsed > 0 ? (double)(sent_total-client->previous_publishes[1])/elapsed : 0);
	cJSON_AddNumberToObject(root, "last_packet_received_timestamp", (double)client->last_packet[0]);
	cJSON_AddNumberToObject(root, "last_packet_sent_timestamp", (double)client->last_packet[1]);
	cJSON_AddNumberToObject(root, "last_publish_received_timestamp", (double)client->last_publish[0]);
	cJSON_AddNumberToObject(root, "last_publish_sent_timestamp", (double)client->last_publish[1]);
	cJSON_AddNumberToObject(root, "last_matched_ack_timestamp", (double)client->last_ack);
	publish_json(metrics, client->topic, root);
	cJSON_Delete(root);
	client->sample_s = now_s;
	client->previous_publishes[0] = received_total;
	client->previous_publishes[1] = sent_total;
	mosquitto_log_printf(MOSQ_LOG_DEBUG, "Flow client snapshot client=%s state=%s received=%" PRIu64 " sent=%" PRIu64,
			client->id, state, received_total, sent_total);
}

static int discover_client(const struct mosquitto *context, void *userdata)
{
	struct flow_metrics *metrics = userdata;
	get_client(metrics, context);
	mosquitto_log_printf(MOSQ_LOG_DEBUG, "Flow discover client=%s tracked=%u",
			mosquitto_client_id(context) ? mosquitto_client_id(context) : "(null)", HASH_COUNT(metrics->clients));
	return MOSQ_ERR_SUCCESS;
}

static void publish_snapshots(struct flow_metrics *metrics, time_t now_s)
{
	struct flow_client *client, *next;
	cJSON *root;
	unsigned int connected = 0;
	mosquitto_apply_on_all_clients(discover_client, metrics);
	HASH_ITER(hh, metrics->clients, client, next){
		if(!client->connected && client->disconnected_s && now_s-client->disconnected_s >= (time_t)metrics->history_seconds
				&& !mosquitto_client(client->id)){
			int result = mosquitto_broker_publish_copy(NULL, client->topic, 0, NULL, 0, true, NULL);
			mosquitto_log_printf(MOSQ_LOG_DEBUG, "Flow expire client=%s retained_delete_result=%d", client->id, result);
			if(result){
				metrics->publish_failures++;
				continue;
			}
			HASH_DEL(metrics->clients, client);
			clear_pending(client);
			mosquitto_free(client->id);
			mosquitto_free(client->topic);
			mosquitto_free(client);
			continue;
		}
		publish_client(metrics, client, now_s);
		if(client->connected){
			connected++;
		}
	}
	root = cJSON_CreateObject();
	if(root){
		cJSON_AddNumberToObject(root, "schema_version", 1);
		cJSON_AddStringToObject(root, "broker_run_id", metrics->run_id);
		cJSON_AddStringToObject(root, "plugin_version", FLOW_VERSION);
		cJSON_AddNumberToObject(root, "snapshot_timestamp", (double)time(NULL));
		cJSON_AddNumberToObject(root, "publish_interval_seconds", metrics->interval);
		cJSON_AddBoolToObject(root, "available", true);
		add_counter(root, "tracked_clients", HASH_COUNT(metrics->clients));
		add_counter(root, "connected_tracked_clients", connected);
		add_counter(root, "untracked_events", metrics->untracked_events);
		add_counter(root, "snapshot_publish_failures", metrics->publish_failures);
	}
	publish_json(metrics, FLOW_PREFIX "/snapshot", root);
	cJSON_Delete(root);
	mosquitto_log_printf(MOSQ_LOG_DEBUG, "Flow broker snapshot clients=%u connected=%u failures=%" PRIu64,
			HASH_COUNT(metrics->clients), connected, metrics->publish_failures);
}

static int flow_callback(int event, void *event_data, void *userdata)
{
	struct flow_metrics *metrics = userdata;
	struct flow_client *client;
	time_t now_s;
	long now_ns;
	mosquitto_log_printf(MOSQ_LOG_DEBUG, "Flow callback event=%d data=%p state=%p", event, event_data, userdata);
	if(event == MOSQ_EVT_TICK){
		struct mosquitto_evt_tick *tick = event_data;
		if(tick->now_s >= metrics->next_publish_s){
			publish_snapshots(metrics, tick->now_s);
			metrics->next_publish_s = tick->now_s + (time_t)metrics->interval;
		}
		tick->next_s = (time_t)metrics->interval;
		return MOSQ_ERR_SUCCESS;
	}
	mosquitto_time_ns(&now_s, &now_ns);
	if(event == MOSQ_EVT_CONNECT){
		struct mosquitto_evt_connect *connected = event_data;
		client = get_client(metrics, connected->client);
		if(client){
			clear_pending(client);
			client->connected = true;
			client->connections++;
			client->keepalive = mosquitto_client_keepalive(connected->client);
			client->disconnected_s = 0;
		}
	}else if(event == MOSQ_EVT_DISCONNECT){
		struct mosquitto_evt_disconnect *disconnected = event_data;
		client = get_client(metrics, disconnected->client);
		if(client){
			client->connected = false;
			client->disconnections++;
			client->disconnect_reason = disconnected->reason;
			client->disconnected_s = now_s;
			if(disconnected->reason == MOSQ_ERR_KEEPALIVE){
				client->keepalive_timeouts++;
			}
			client->snapshot.version = MOSQ_PACKET_EVENT_VERSION;
			mosquitto_client_flow_snapshot(disconnected->client, &client->snapshot);
			clear_pending(client);
		}
	}else if(event == MOSQ_EVT_PACKET){
		struct mosquitto_evt_packet *packet = event_data;
		unsigned int direction = packet->outgoing ? 1U : 0U;
		unsigned int type = packet->command >> 4;
		if(packet->version != MOSQ_PACKET_EVENT_VERSION || type == 0 || type > 15){
			metrics->untracked_events++;
			return MOSQ_ERR_SUCCESS;
		}
		client = get_client(metrics, packet->client);
		if(!client){
			return MOSQ_ERR_SUCCESS;
		}
		client->packets[direction][type]++;
		client->bytes[direction] += packet->packet_bytes;
		client->last_packet[direction] = time(NULL);
		if(packet->result){
			client->processing_errors++;
		}
		if(type == 3){
			track_publish(metrics, client, packet);
		}else if(type >= 4 && type <= 7 && !packet->result){
			track_ack(client, packet);
		}
	}
	return MOSQ_ERR_SUCCESS;
}

int mosquitto_plugin_version(int supported_version_count, const int *supported_versions)
{
	mosquitto_log_printf(MOSQ_LOG_DEBUG, "Flow plugin version negotiation count=%d", supported_version_count);
	for(int index=0; index<supported_version_count; index++){
		if(supported_versions[index] == 5){
			return 5;
		}
	}
	return -1;
}

int mosquitto_plugin_init(mosquitto_plugin_id_t *identifier, void **userdata, struct mosquitto_opt *options, int option_count)
{
	struct flow_metrics *metrics = mosquitto_calloc(1, sizeof(*metrics));
	int result;
	time_t now_s;
	long now_ns;
	mosquitto_log_printf(MOSQ_LOG_DEBUG, "Flow plugin init options=%d state=%p", option_count, (void *)metrics);
	if(!metrics){
		return MOSQ_ERR_NOMEM;
	}
	metrics->identifier = identifier;
	metrics->interval = 10;
	metrics->ack_timeout = 60;
	metrics->backlog_age = 300;
	metrics->max_clients = 1000;
	metrics->history_seconds = 3600;
	for(int index=0; index<option_count; index++){
		char *end;
		unsigned long value;
		unsigned int *target = NULL;
		if(!strcmp(options[index].key, "interval_seconds")) target = &metrics->interval;
		else if(!strcmp(options[index].key, "ack_timeout_seconds")) target = &metrics->ack_timeout;
		else if(!strcmp(options[index].key, "backlog_age_seconds")) target = &metrics->backlog_age;
		else if(!strcmp(options[index].key, "max_clients")) target = &metrics->max_clients;
		else if(!strcmp(options[index].key, "history_seconds")) target = &metrics->history_seconds;
		errno = 0;
		value = strtoul(options[index].value, &end, 10);
		if(!target || !options[index].value[0] || *end || errno || value == 0 || value > 1000000){
			mosquitto_log_printf(MOSQ_LOG_ERR, "Flow invalid option key=%s value=%s", options[index].key, options[index].value);
			mosquitto_free(metrics);
			return MOSQ_ERR_INVAL;
		}
		*target = (unsigned int)value;
		mosquitto_log_printf(MOSQ_LOG_DEBUG, "Flow option key=%s value=%lu", options[index].key, value);
	}
	mosquitto_time_ns(&now_s, &now_ns);
	snprintf(metrics->run_id, sizeof(metrics->run_id), "%lld-%lld-%ld", (long long)time(NULL), (long long)now_s, now_ns);
	mosquitto_plugin_set_info(identifier, "flow-metrics", FLOW_VERSION);
	for(size_t index=0; index<sizeof(flow_events)/sizeof(flow_events[0]); index++){
		result = mosquitto_callback_register(identifier, flow_events[index], flow_callback, NULL, metrics);
		if(result){
			mosquitto_log_printf(MOSQ_LOG_ERR, "Flow callback registration failed event=%d result=%d; patched packet API required", flow_events[index], result);
			for(size_t registered=0; registered<index; registered++){
				mosquitto_callback_unregister(identifier, flow_events[registered], flow_callback, NULL);
			}
			mosquitto_free(metrics);
			return result;
		}
	}
	*userdata = metrics;
	mosquitto_log_printf(MOSQ_LOG_INFO, "Flow metrics ready namespace=%s run=%s interval=%u max_clients=%u", FLOW_PREFIX, metrics->run_id, metrics->interval, metrics->max_clients);
	return MOSQ_ERR_SUCCESS;
}

int mosquitto_plugin_cleanup(void *userdata, struct mosquitto_opt *options, int option_count)
{
	struct flow_metrics *metrics = userdata;
	struct flow_client *client, *next;
	UNUSED(options);
	UNUSED(option_count);
	mosquitto_log_printf(MOSQ_LOG_DEBUG, "Flow plugin cleanup state=%p", userdata);
	if(!metrics){
		return MOSQ_ERR_SUCCESS;
	}
	for(size_t index=0; index<sizeof(flow_events)/sizeof(flow_events[0]); index++){
		mosquitto_callback_unregister(metrics->identifier, flow_events[index], flow_callback, NULL);
	}
	HASH_ITER(hh, metrics->clients, client, next){
		HASH_DEL(metrics->clients, client);
		clear_pending(client);
		mosquitto_free(client->id);
		mosquitto_free(client->topic);
		mosquitto_free(client);
	}
	mosquitto_free(metrics);
	return MOSQ_ERR_SUCCESS;
}