#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/icmp.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/wifi_mgmt.h>

LOG_MODULE_REGISTER(esp32_ping, LOG_LEVEL_DBG);

BUILD_ASSERT(sizeof(CONFIG_WIFI_SSID) > 1,
	     "CONFIG_WIFI_SSID is empty. Copy overlay.conf.example to overlay.conf and rebuild.");
BUILD_ASSERT(sizeof(CONFIG_WIFI_PSK) > 1,
	     "CONFIG_WIFI_PSK is empty. Copy overlay.conf.example to overlay.conf and rebuild.");

#define TARGET_IP "1.1.1.1"

#define PING_STACK_SIZE 2048
#define PING_PRIORITY 7
#define PING_TIMEOUT_MS 2000
#define PING_INTERVAL_S 3

static K_SEM_DEFINE(ipv4_ready_sem, 0, 1);
static K_SEM_DEFINE(ping_reply_sem, 0, 1);

static struct net_mgmt_event_callback wifi_cb;
static struct net_mgmt_event_callback ipv4_cb;

struct ping_state {
	int64_t send_time;
	int64_t rtt_ms;
};

static enum net_verdict echo_reply_handler(
	struct net_icmp_ctx *ctx,
	struct net_pkt *pkt,
	struct net_icmp_ip_hdr *ip_hdr,
	struct net_icmp_hdr *icmp_hdr,
	void *user_data
)
{
	struct ping_state *state = user_data;
	
	if(state != NULL)
	{
		state->rtt_ms = k_uptime_get() - state->send_time;
	}

	k_sem_give(&ping_reply_sem);
	return NET_CONTINUE;
}

static void wifi_event_handler(
	struct net_mgmt_event_callback *cb,
	uint64_t mgmt_event,
	struct net_if *iface
)
{
	if(mgmt_event == NET_EVENT_WIFI_CONNECT_RESULT)
	{
		const struct wifi_status *status = cb->info;
		if (status != NULL && status->status == 0) {
			LOG_INF("Wi-Fi connected; Starting DHCPv4");
			net_dhcpv4_start(iface);
		} else if (status != NULL) {
			LOG_ERR("Wi-Fi connection failed: %s (%d)",
				wifi_conn_status_txt(status->conn_status), status->conn_status);
		} else {
			LOG_ERR("Wi-Fi connection failed");
		}
	}
}

static void ipv4_event_handler(
	struct net_mgmt_event_callback *cb,
	uint64_t mgmt_event,
	struct net_if *iface
)
{
	if(mgmt_event == NET_EVENT_IPV4_ADDR_ADD)
	{
		char addr_str[NET_IPV4_ADDR_LEN];
		net_addr_ntop(
			AF_INET,
			&iface->config.ip.ipv4->unicast[0].ipv4.address.in_addr,
			addr_str,
			sizeof(addr_str)
		);
		LOG_INF("IPv4 acquired: %s", addr_str);
		k_sem_give(&ipv4_ready_sem);
	}
}

void ping_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	struct net_icmp_ctx icmp_ctx;
	struct sockaddr_in dst = {
		.sin_family = AF_INET,
	};
	struct ping_state state = {0};
	uint16_t seq = 1;

	k_sem_take(&ipv4_ready_sem, K_FOREVER);

	struct net_if *iface = net_if_get_default();
	if(net_addr_pton(AF_INET, TARGET_IP, &dst.sin_addr) < 0)
	{
		LOG_ERR("Invalid target IP address: %s", TARGET_IP);
		return;
	}

	int ret = net_icmp_init_ctx(
		&icmp_ctx,
		AF_INET,
		NET_ICMPV4_ECHO_REPLY,
		0,
		echo_reply_handler
	);

	if(ret < 0)
	{
		LOG_ERR("Failed to init ICMP context (%d)", ret);
		return;
	}

	LOG_INF("Ping thread active; targeting %s", TARGET_IP);

	while(1)
	{
		struct net_icmp_ping_params params = {
			.identifier = 0x1234,
			.sequence = seq++,
			.tc_tos = 0,
			.priority = 0,
			.data = NULL,
			.data_size = 0,
		};

		k_sem_reset(&ping_reply_sem);
		state.send_time = k_uptime_get();

		ret = net_icmp_send_echo_request(
			&icmp_ctx,
			iface,
			(struct sockaddr *)&dst,
			&params,
			&state
		);

		if(ret < 0)
		{
			LOG_ERR("ICMP send failed (%d)", ret);
		}
		else if (k_sem_take(&ping_reply_sem, K_MSEC(PING_TIMEOUT_MS)) == 0)
		{
			LOG_INF("Reply from %s: seq=%u time=%lld ms", TARGET_IP, params.sequence, state.rtt_ms);
		}
		else
		{
			LOG_WRN("Request timed out (seq=%u)", params.sequence);
		}

		k_sleep(K_SECONDS(PING_INTERVAL_S));
	}
}

K_THREAD_DEFINE(
	ping_tid,
	PING_STACK_SIZE,
	ping_thread,
	NULL,
	NULL,
	NULL,
	PING_PRIORITY,
	0,
	0
);

int main(void)
{
	struct net_if *iface = net_if_get_default();
	net_mgmt_init_event_callback(
		&wifi_cb,
		wifi_event_handler,
		NET_EVENT_WIFI_CONNECT_RESULT
	);
	net_mgmt_add_event_callback(&wifi_cb);
	net_mgmt_init_event_callback(
		&ipv4_cb,
		ipv4_event_handler,
		NET_EVENT_IPV4_ADDR_ADD
	);
	net_mgmt_add_event_callback(&ipv4_cb);

	struct wifi_connect_req_params cnx_params = {
		.ssid = (const uint8_t *)CONFIG_WIFI_SSID,
		.ssid_length = sizeof(CONFIG_WIFI_SSID) - 1,
		.psk = (const uint8_t *)CONFIG_WIFI_PSK,
		.psk_length = sizeof(CONFIG_WIFI_PSK) - 1,
		.channel = WIFI_CHANNEL_ANY,
		.security = WIFI_SECURITY_TYPE_PSK,
		.band = WIFI_FREQ_BAND_2_4_GHZ,
		.mfp = WIFI_MFP_OPTIONAL,
	};

	LOG_INF("Connecting to %s...", CONFIG_WIFI_SSID);
	int ret = net_mgmt(
		NET_REQUEST_WIFI_CONNECT,
		iface,
		&cnx_params,
		sizeof(cnx_params)
	);
	if(ret < 0)
	{
		LOG_ERR("Wi-Fi connect request failed (%d)", ret);
	}
	return 0;
}