/**
 * ADS1292R EOG + BLE Main Application
 *
 * Step 1: SPI 통신 테스트 (Chip ID 읽기)
 * Step 2: EOG 데이터 연속 수신 및 로그 출력
 * Step 3: BLE로 모바일 앱에 전송 (TODO)
 *
 * Pin connections (conflict-free):
 *   SCK   -> P0.27
 *   MOSI  -> P0.26
 *   MISO  -> P1.08
 *   CS    -> P0.31
 *   DRDY  -> P0.03
 *   START -> P0.04
 *   PWDN  -> P0.28
 *   VDD   -> 3.3V
 *   GND   -> GND
 */

#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>
#include <dk_buttons_and_leds.h>

#include "ads1292r.h"

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

/* LED indicators */
#define LED_SPI_OK    DK_LED1   /* SPI 통신 성공 */
#define LED_DATA      DK_LED2   /* 데이터 수신 중 */
#define LED_BLE       DK_LED3   /* BLE 연결 */
#define LED_ERROR     DK_LED4   /* 에러 */

/* Sample counter for logging (every N samples) */
#define LOG_EVERY_N   25  /* 250 SPS -> 0.1초마다 로그 (10Hz) */

int main(void)
{
	int ret;
	struct ads1292r_data eog_data;
	uint32_t sample_count = 0;

	LOG_INF("=================================");
	LOG_INF("  ADS1292R EOG Sensor Start");
	LOG_INF("=================================");

	/* Initialize LEDs */
	ret = dk_leds_init();
	if (ret) {
		LOG_ERR("LED init failed: %d", ret);
	}

	/* All LEDs off */
	dk_set_led(LED_SPI_OK, 0);
	dk_set_led(LED_DATA, 0);
	dk_set_led(LED_BLE, 0);
	dk_set_led(LED_ERROR, 0);

	/* ===== Step 1: ADS1292R Initialize ===== */
	LOG_INF("Initializing ADS1292R...");
	ret = ads1292r_init();
	if (ret < 0) {
		LOG_ERR("ADS1292R init failed: %d", ret);
		dk_set_led(LED_ERROR, 1);
		return ret;
	}

	/* ===== Step 2: Read Chip ID (SPI Test) ===== */
	uint8_t chip_id = ads1292r_read_id();
	if (chip_id == ADS1292R_CHIP_ID) {
		LOG_INF("Chip ID OK: 0x%02X (ADS1292R)", chip_id);
		dk_set_led(LED_SPI_OK, 1);  /* LED1 ON = SPI 성공 */
	} else if (chip_id == ADS1292_CHIP_ID) {
		LOG_WRN("Chip ID: 0x%02X (ADS1292, not R version)", chip_id);
		dk_set_led(LED_SPI_OK, 1);
	} else {
		LOG_ERR("Unexpected Chip ID: 0x%02X (expected 0x73)", chip_id);
		LOG_ERR("Check SPI wiring!");
		dk_set_led(LED_ERROR, 1);
		return -EIO;
	}

	/* ===== Step 3: Configure for EOG ===== */
	LOG_INF("Configuring for EOG measurement...");
	ret = ads1292r_configure_eog();
	if (ret < 0) {
		LOG_ERR("EOG config failed: %d", ret);
		dk_set_led(LED_ERROR, 1);
		return ret;
	}

	/* ===== Step 4: Start Data Acquisition ===== */
	LOG_INF("Starting data acquisition (250 SPS)...");
	ret = ads1292r_start();
	if (ret < 0) {
		LOG_ERR("Start failed: %d", ret);
		dk_set_led(LED_ERROR, 1);
		return ret;
	}

	LOG_INF("Reading EOG data...");

	/* ===== Main Loop: Read EOG Data ===== */
	int64_t last_data_time = k_uptime_get();
	uint32_t stall_recoveries = 0;

	while (1) {
		if (ads1292r_data_ready()) {
			ret = ads1292r_read_data(&eog_data);
			if (ret < 0) {
				LOG_ERR("Read error: %d", ret);
				continue;
			}

			sample_count++;
			last_data_time = k_uptime_get();

			/* Log every 50 samples (0.2 seconds at 250 SPS) */
			if (sample_count % 50 == 0) {
				dk_set_led(LED_DATA, (sample_count / 50) % 2);
				LOG_INF("#%u | CH1: %d | CH2: %d",
					sample_count, eog_data.ch1, eog_data.ch2);
			}
		} else {
			/* Check if DRDY has been inactive for too long (>500ms) */
			int64_t now = k_uptime_get();
			if ((now - last_data_time) > 500) {
				stall_recoveries++;
				LOG_WRN("DRDY stall! Full HW reset (#%u, recovery %u)",
					sample_count, stall_recoveries);

				/* Full hardware reset - same as init sequence */
				ads1292r_init();
				k_msleep(100);
				ads1292r_read_id();
				ads1292r_configure_eog();
				k_msleep(100);
				ads1292r_start();

				last_data_time = k_uptime_get();
			}
		}

		k_usleep(100);
	}

	return 0;
}
