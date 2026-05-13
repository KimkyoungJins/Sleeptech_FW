/**
 * ADS1292R EOG + PDM audio over BLE NUS
 *
 * Two data streams share one NUS notify channel, distinguished by a
 * 1-byte type header:
 *   0x01 EOG     : 25 samples (100 ms @ 250 SPS) of int32 LE ch1, ch2  →  201 B
 *   0x02 AUDIO   : 16 kHz / 16-bit mono PDM, chunked at 240 B data    →  241 B
 *
 * Target board: XIAO BLE Sense (xiao_ble/nrf52840/sense).
 *
 * Pin connections (XIAO connector pads):
 *   ADS1292R SPI on spi2
 *     SCK   -> P1.13 (D8)
 *     MOSI  -> P1.15 (D10)
 *     MISO  -> P1.14 (D9)
 *     CS    -> P0.29 (D3)   manual GPIO
 *   ADS1292R control
 *     DRDY  -> P0.03 (D1)
 *     START -> P0.04 (D4)
 *     PWDN  -> P0.28 (D2)
 *   PDM (onboard MSM261D3526)
 *     CLK = P1.00, DIN = P0.16, EN = P1.10
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/audio/dmic.h>
#include <zephyr/settings/settings.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/uuid.h>
#include <bluetooth/services/nus.h>
#include <dk_buttons_and_leds.h>
#include <soc.h>
#include <string.h>

#include "ads1292r.h"

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

/* ===== LED map (XIAO BLE Sense has 3 LEDs: R/G/B) ===== */
#define LED_SPI_OK    DK_LED1   /* SPI handshake OK */
#define LED_DATA      DK_LED2   /* toggles as samples flow */
#define LED_BLE       DK_LED3   /* BLE link up */

/* ===== Packet framing ===== */
#define PKT_TYPE_EOG       0x01
#define PKT_TYPE_AUDIO     0x02
#define NUS_PAYLOAD_MAX    243   /* MTU 247 − 4 ATT/handle overhead, conservative */

/* ===== EOG batching ===== */
#define EOG_BATCH_SAMPLES  25                          /* 100 ms @ 250 SPS */
#define EOG_SAMPLE_BYTES   8                           /* int32 ch1 + int32 ch2 LE */
#define EOG_PAYLOAD_BYTES  (EOG_BATCH_SAMPLES * EOG_SAMPLE_BYTES) /* 200 */

/* ===== PDM (16 kHz / 16-bit mono, 100 ms blocks) ===== */
#define PDM_SAMPLE_RATE    16000
#define PDM_BIT_WIDTH      16
#define PDM_CHANNELS       1
#define PDM_BLOCK_BYTES    (sizeof(int16_t) * (PDM_SAMPLE_RATE / 10) * PDM_CHANNELS)
#define PDM_BLOCK_COUNT    30
#define PDM_READ_TIMEOUT   1000
#define AUDIO_CHUNK_BYTES  240   /* even (int16-aligned), fits 1B header + 240 ≤ MTU */

K_MEM_SLAB_DEFINE_STATIC(audio_slab, PDM_BLOCK_BYTES, PDM_BLOCK_COUNT, 4);

#define HAS_DMIC DT_NODE_HAS_STATUS(DT_NODELABEL(dmic_dev), okay)
#if HAS_DMIC
static const struct device *const dmic_dev = DEVICE_DT_GET(DT_NODELABEL(dmic_dev));
#endif

/* ===== BLE state ===== */
#define DEVICE_NAME      CONFIG_BT_DEVICE_NAME
#define DEVICE_NAME_LEN  (sizeof(DEVICE_NAME) - 1)

static K_SEM_DEFINE(ble_init_ok, 0, 1);
static struct bt_conn *current_conn;
static atomic_t nus_notif_enabled = ATOMIC_INIT(0);
static struct k_work adv_work;

static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA(BT_DATA_NAME_COMPLETE, DEVICE_NAME, DEVICE_NAME_LEN),
};

static const struct bt_data sd[] = {
	BT_DATA_BYTES(BT_DATA_UUID128_ALL, BT_UUID_NUS_VAL),
};

static void adv_work_handler(struct k_work *work)
{
	int err = bt_le_adv_start(BT_LE_ADV_CONN_FAST_2, ad, ARRAY_SIZE(ad),
				  sd, ARRAY_SIZE(sd));
	if (err) {
		LOG_ERR("Advertising failed (err %d)", err);
	} else {
		LOG_INF("Advertising started");
	}
}

static void connected(struct bt_conn *conn, uint8_t err)
{
	char addr[BT_ADDR_LE_STR_LEN];

	if (err) {
		LOG_ERR("Connection failed (err 0x%02x)", err);
		return;
	}

	bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));
	LOG_INF("Connected to %s", addr);
	current_conn = bt_conn_ref(conn);
	dk_set_led_on(LED_BLE);

	const struct bt_conn_le_phy_param phy_param = {
		.options = BT_CONN_LE_PHY_OPT_NONE,
		.pref_tx_phy = BT_GAP_LE_PHY_2M,
		.pref_rx_phy = BT_GAP_LE_PHY_2M,
	};
	int phy_err = bt_conn_le_phy_update(current_conn, &phy_param);
	if (phy_err) {
		LOG_WRN("PHY update failed: %d", phy_err);
	}

	const struct bt_le_conn_param conn_param = {
		.interval_min = 12,  /* 15 ms */
		.interval_max = 12,
		.latency = 0,
		.timeout = 400,      /* 4 s supervision */
	};
	int cp_err = bt_conn_le_param_update(current_conn, &conn_param);
	if (cp_err) {
		LOG_WRN("Conn param update failed: %d", cp_err);
	}
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	LOG_INF("Disconnected (reason 0x%02x)", reason);
	if (current_conn) {
		bt_conn_unref(current_conn);
		current_conn = NULL;
		dk_set_led_off(LED_BLE);
		atomic_set(&nus_notif_enabled, 0);
	}
	k_work_submit(&adv_work);
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected,
	.disconnected = disconnected,
};

static void on_nus_send_enabled(enum bt_nus_send_status status)
{
	bool enabled = (status == BT_NUS_SEND_STATUS_ENABLED);
	atomic_set(&nus_notif_enabled, enabled ? 1 : 0);
	LOG_INF("NUS notifications %s", enabled ? "enabled" : "disabled");
}

static void on_nus_received(struct bt_conn *conn, const uint8_t *data, uint16_t len)
{
	LOG_INF("[RX from app] %u bytes", len);
}

static struct bt_nus_cb nus_cb = {
	.received = on_nus_received,
	.send_enabled = on_nus_send_enabled,
};

/* ===== Typed NUS send (single notify, stack buffer) ===== */
static int nus_send_typed(uint8_t type, const uint8_t *data, size_t len)
{
	uint8_t buf[NUS_PAYLOAD_MAX + 1];

	if (len > NUS_PAYLOAD_MAX) {
		return -EINVAL;
	}
	if (!current_conn || !atomic_get(&nus_notif_enabled)) {
		return -ENOTCONN;
	}

	buf[0] = type;
	memcpy(&buf[1], data, len);
	return bt_nus_send(current_conn, buf, len + 1);
}

/* Send long audio buffer as a sequence of typed chunks. */
static void nus_send_audio_chunked(const uint8_t *data, size_t len)
{
	size_t sent = 0;
	int64_t start = k_uptime_get();

	while (sent < len) {
		if (k_uptime_get() - start > 100) {
			/* Drop the rest of the block rather than hold up the next one. */
			LOG_WRN("Audio send timeout (sent %u/%u)", (unsigned)sent, (unsigned)len);
			return;
		}

		size_t chunk = MIN((size_t)AUDIO_CHUNK_BYTES, len - sent);
		int err = nus_send_typed(PKT_TYPE_AUDIO, data + sent, chunk);
		if (err == -ENOMEM) {
			k_sleep(K_MSEC(1));
			continue;
		}
		if (err) {
			LOG_WRN("Audio nus_send err %d", err);
			return;
		}
		sent += chunk;
	}
}

/* ===== PDM thread ===== */
#if HAS_DMIC

#define DMIC_STACK_SIZE 8192
#define DMIC_PRIORITY   6

static void dmic_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1); ARG_UNUSED(p2); ARG_UNUSED(p3);

	if (!device_is_ready(dmic_dev)) {
		LOG_ERR("DMIC device not ready");
		return;
	}

	/* Wait until BLE is up so the first block doesn't get dropped. */
	k_sem_take(&ble_init_ok, K_FOREVER);

	struct dmic_cfg cfg = {0};
	struct pcm_stream_cfg stream = {0};

	stream.pcm_width = PDM_BIT_WIDTH;
	stream.mem_slab  = &audio_slab;
	stream.pcm_rate  = PDM_SAMPLE_RATE;
	stream.block_size = PDM_BLOCK_BYTES;

	cfg.io.min_pdm_clk_freq = 1000000;
	cfg.io.max_pdm_clk_freq = 4000000;
	cfg.io.min_pdm_clk_dc   = 40;
	cfg.io.max_pdm_clk_dc   = 60;
	cfg.streams = &stream;
	cfg.channel.req_num_streams = 1;
	cfg.channel.req_num_chan    = PDM_CHANNELS;
	cfg.channel.req_chan_map_lo = dmic_build_channel_map(0, 0, PDM_CHAN_LEFT);

	int ret = dmic_configure(dmic_dev, &cfg);
	if (ret < 0) {
		LOG_ERR("dmic_configure: %d", ret);
		return;
	}

	/* +20 dB analog gain on both PDM channels (left mic is what we read). */
	NRF_PDM->GAINL = 0x50;
	NRF_PDM->GAINR = 0x50;

	ret = dmic_trigger(dmic_dev, DMIC_TRIGGER_START);
	if (ret < 0) {
		LOG_ERR("dmic_trigger START: %d", ret);
		return;
	}
	LOG_INF("DMIC started (%u Hz, %u-bit, %u ch, %u B/block)",
		PDM_SAMPLE_RATE, PDM_BIT_WIDTH, PDM_CHANNELS, (unsigned)PDM_BLOCK_BYTES);

	uint32_t blocks_total = 0;
	int64_t last_stats = k_uptime_get();

	while (1) {
		void *buffer;
		uint32_t size;

		ret = dmic_read(dmic_dev, 0, &buffer, &size, PDM_READ_TIMEOUT);
		if (ret < 0) {
			LOG_WRN("dmic_read: %d (skip)", ret);
			continue;
		}

		blocks_total++;

		if (current_conn && atomic_get(&nus_notif_enabled)) {
			nus_send_audio_chunked((const uint8_t *)buffer, size);
		}

		k_mem_slab_free(&audio_slab, buffer);

		int64_t now = k_uptime_get();
		if (now - last_stats >= 1000) {
			uint32_t free_slabs = k_mem_slab_num_free_get(&audio_slab);
			LOG_INF("[Audio] %u blocks/s, free slabs %u/%u",
				blocks_total, free_slabs, PDM_BLOCK_COUNT);
			blocks_total = 0;
			last_stats = now;
		}
	}
}

K_THREAD_DEFINE(dmic_thread_id, DMIC_STACK_SIZE, dmic_thread,
		NULL, NULL, NULL, DMIC_PRIORITY, 0, 0);

#endif /* HAS_DMIC */

/* ===== Main: BLE init + EOG loop ===== */
int main(void)
{
	int ret;
	struct ads1292r_data eog_data;
	static uint8_t eog_payload[EOG_PAYLOAD_BYTES];
	size_t eog_idx = 0;
	uint32_t sample_count = 0;

	LOG_INF("=================================");
	LOG_INF("  ADS1292R EOG + PDM BLE Start");
	LOG_INF("=================================");

	ret = dk_leds_init();
	if (ret) {
		LOG_WRN("LED init failed: %d", ret);
	}

	/* ===== BLE bring-up ===== */
	ret = bt_enable(NULL);
	if (ret) {
		LOG_ERR("bt_enable: %d", ret);
		return ret;
	}
	LOG_INF("Bluetooth initialized");

	if (IS_ENABLED(CONFIG_SETTINGS)) {
		settings_load();
	}

	ret = bt_nus_init(&nus_cb);
	if (ret) {
		LOG_ERR("bt_nus_init: %d", ret);
		return ret;
	}

	k_work_init(&adv_work, adv_work_handler);
	k_work_submit(&adv_work);

	/* Release the audio thread now that BLE is up. */
	k_sem_give(&ble_init_ok);

	/* ===== ADS1292R bring-up ===== */
	if (ads1292r_init() < 0) {
		LOG_ERR("ADS1292R init failed");
		return -EIO;
	}

	uint8_t chip_id = ads1292r_read_id();
	if (chip_id == ADS1292R_CHIP_ID) {
		LOG_INF("Chip ID OK: 0x%02X (ADS1292R)", chip_id);
		dk_set_led_on(LED_SPI_OK);
	} else if (chip_id == ADS1292_CHIP_ID) {
		LOG_WRN("Chip ID 0x%02X (ADS1292, not R version)", chip_id);
		dk_set_led_on(LED_SPI_OK);
	} else {
		LOG_ERR("Unexpected chip ID 0x%02X (expected 0x73)", chip_id);
		return -EIO;
	}

	if (ads1292r_configure_eog() < 0) {
		LOG_ERR("EOG configure failed");
		return -EIO;
	}
	if (ads1292r_start() < 0) {
		LOG_ERR("EOG start failed");
		return -EIO;
	}

	LOG_INF("Streaming EOG (250 SPS, batch %u samples = %u B payload)",
		(unsigned)EOG_BATCH_SAMPLES, (unsigned)EOG_PAYLOAD_BYTES);

	int64_t last_data_time = k_uptime_get();

	while (1) {
		if (ads1292r_data_ready()) {
			ret = ads1292r_read_data(&eog_data);
			if (ret < 0) {
				LOG_WRN("EOG read err %d", ret);
				continue;
			}

			sample_count++;
			last_data_time = k_uptime_get();

			sys_put_le32((uint32_t)eog_data.ch1, &eog_payload[eog_idx]);
			sys_put_le32((uint32_t)eog_data.ch2, &eog_payload[eog_idx + 4]);
			eog_idx += EOG_SAMPLE_BYTES;

			if (eog_idx >= EOG_PAYLOAD_BYTES) {
				int err = nus_send_typed(PKT_TYPE_EOG, eog_payload, eog_idx);
				if (err && err != -ENOTCONN && err != -ENOMEM) {
					LOG_WRN("EOG nus_send err %d", err);
				}
				eog_idx = 0;
				dk_set_led(LED_DATA, (sample_count / EOG_BATCH_SAMPLES) & 1);

				if ((sample_count % (EOG_BATCH_SAMPLES * 10)) == 0) {
					LOG_INF("#%u | CH1: %d | CH2: %d",
						sample_count, eog_data.ch1, eog_data.ch2);
				}
			}
		} else {
			int64_t now = k_uptime_get();
			if ((now - last_data_time) > 500) {
				LOG_WRN("DRDY stall (#%u), full HW reset", sample_count);
				ads1292r_init();
				k_msleep(100);
				ads1292r_read_id();
				ads1292r_configure_eog();
				k_msleep(100);
				ads1292r_start();
				last_data_time = k_uptime_get();
				eog_idx = 0;
			}
		}

		k_usleep(100);
	}

	return 0;
}
