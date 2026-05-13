/**
 * ADS1292R SPI Driver for nRF52840 (Zephyr / nRF Connect SDK)
 * - Manual CS control via GPIO (not through SPI driver)
 * - Proper timing per ADS1292R datasheet
 */

#include "ads1292r.h"

#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(ads1292r, LOG_LEVEL_INF);

/* ===== Pin Definitions ===== */
#define CS_PIN    29  /* P0.29 (XIAO BLE Sense D3) */

/* ===== SPI Device (no CS in SPI config - we handle it manually) ===== */
static const struct device *spi_dev;
static struct spi_config spi_cfg = {
	.frequency = 250000,   /* 250 kHz — safe for jumper-wire breadboard setup */
	.operation = SPI_WORD_SET(8) | SPI_OP_MODE_MASTER | SPI_MODE_CPHA,
};

/* ===== GPIO Device ===== */
static const struct device *gpio0_dev;
/* gpio1_dev only needed if using P1.xx pins for DRDY/START/PWDN */

/* ===== Manual CS control ===== */
static void cs_low(void)
{
	gpio_pin_set(gpio0_dev, CS_PIN, 0);
	k_busy_wait(10);  /* tCSS: CS low to first SCLK */
}

static void cs_high(void)
{
	k_busy_wait(10);
	gpio_pin_set(gpio0_dev, CS_PIN, 1);
	k_busy_wait(10);
}

/* ===== Low-level SPI helpers ===== */

static int spi_send_cmd(uint8_t cmd)
{
	uint8_t tx_buf[1] = {cmd};
	struct spi_buf tx = {.buf = tx_buf, .len = 1};
	struct spi_buf_set tx_set = {.buffers = &tx, .count = 1};

	cs_low();
	int ret = spi_write(spi_dev, &spi_cfg, &tx_set);
	cs_high();
	k_busy_wait(50);  /* inter-command delay */
	return ret;
}

static int spi_write_reg(uint8_t addr, uint8_t val)
{
	uint8_t tx_buf[3] = {
		ADS1292R_CMD_WREG(addr),
		0x00,  /* Write 1 register (n-1 = 0) */
		val,
	};
	struct spi_buf tx = {.buf = tx_buf, .len = 3};
	struct spi_buf_set tx_set = {.buffers = &tx, .count = 1};

	cs_low();
	int ret = spi_write(spi_dev, &spi_cfg, &tx_set);
	cs_high();
	k_busy_wait(50);
	return ret;
}

static uint8_t spi_read_reg(uint8_t addr)
{
	uint8_t tx_buf[3] = {
		ADS1292R_CMD_RREG(addr),
		0x00,  /* Read 1 register (n-1 = 0) */
		0x00,  /* dummy clock to shift data out */
	};
	uint8_t rx_buf[3] = {0};

	struct spi_buf tx = {.buf = tx_buf, .len = 3};
	struct spi_buf_set tx_set = {.buffers = &tx, .count = 1};
	struct spi_buf rx = {.buf = rx_buf, .len = 3};
	struct spi_buf_set rx_set = {.buffers = &rx, .count = 1};

	cs_low();
	spi_transceive(spi_dev, &spi_cfg, &tx_set, &rx_set);
	cs_high();
	k_busy_wait(50);

	return rx_buf[2];
}

/* ===== API Implementation ===== */

int ads1292r_init(void)
{
	int ret;

	/* Get SPI device from board alias */
	spi_dev = DEVICE_DT_GET(DT_ALIAS(ads1292r_spi));
	if (!device_is_ready(spi_dev)) {
		LOG_ERR("SPI device not ready");
		return -ENODEV;
	}
	LOG_INF("SPI device ready");

	/* Get GPIO devices */
	gpio0_dev = DEVICE_DT_GET(DT_NODELABEL(gpio0));
	if (!device_is_ready(gpio0_dev)) {
		LOG_ERR("GPIO0 device not ready");
		return -ENODEV;
	}

	/* CS pin - manual GPIO control (output, initially HIGH = deselected) */
	ret = gpio_pin_configure(gpio0_dev, CS_PIN, GPIO_OUTPUT_ACTIVE);
	if (ret < 0) {
		LOG_ERR("Failed to configure CS pin: %d", ret);
		return ret;
	}
	gpio_pin_set(gpio0_dev, CS_PIN, 1);  /* CS HIGH = deselected */

	/* DRDY pin (input, pull-up) */
	ret = gpio_pin_configure(gpio0_dev, ADS1292R_DRDY_PIN,
				 GPIO_INPUT | GPIO_PULL_UP);
	if (ret < 0) {
		LOG_ERR("Failed to configure DRDY pin: %d", ret);
		return ret;
	}

	/* START pin (output, initially LOW) */
	ret = gpio_pin_configure(gpio0_dev, ADS1292R_START_PIN,
				 GPIO_OUTPUT_INACTIVE);
	if (ret < 0) {
		LOG_ERR("Failed to configure START pin: %d", ret);
		return ret;
	}

	/* PWDN pin (output, initially HIGH = normal) */
	ret = gpio_pin_configure(gpio0_dev, ADS1292R_PWDN_PIN,
				 GPIO_OUTPUT_ACTIVE);
	if (ret < 0) {
		LOG_ERR("Failed to configure PWDN pin: %d", ret);
		return ret;
	}

	/* ===== Hardware Reset Sequence ===== */
	LOG_INF("Resetting ADS1292R...");

	/* Power down */
	gpio_pin_set(gpio0_dev, ADS1292R_PWDN_PIN, 0);
	k_msleep(200);

	/* Power up */
	gpio_pin_set(gpio0_dev, ADS1292R_PWDN_PIN, 1);
	k_msleep(500);  /* Wait for power-on reset (tPOR = 2^18 tCLK) */

	/* Send SDATAC to exit continuous read mode (required before register access) */
	spi_send_cmd(ADS1292R_CMD_SDATAC);
	k_msleep(100);

	/* Send RESET command */
	spi_send_cmd(ADS1292R_CMD_RESET);
	k_msleep(500);

	/* Send SDATAC again after reset */
	spi_send_cmd(ADS1292R_CMD_SDATAC);
	k_msleep(100);

	LOG_INF("ADS1292R initialized");
	return 0;
}

uint8_t ads1292r_read_id(void)
{
	/* Make sure we're not in RDATAC mode */
	spi_send_cmd(ADS1292R_CMD_SDATAC);
	k_msleep(50);

	/* Try reading ID register multiple times */
	uint8_t id = 0;
	for (int i = 0; i < 5; i++) {
		id = spi_read_reg(ADS1292R_REG_ID);
		LOG_INF("Attempt %d - Chip ID: 0x%02X", i + 1, id);
		if (id == ADS1292R_CHIP_ID || id == ADS1292_CHIP_ID) {
			break;
		}
		k_msleep(50);
	}

	/* Also read CONFIG1 and CONFIG2 for debugging */
	uint8_t cfg1 = spi_read_reg(ADS1292R_REG_CONFIG1);
	uint8_t cfg2 = spi_read_reg(ADS1292R_REG_CONFIG2);
	LOG_INF("CONFIG1: 0x%02X, CONFIG2: 0x%02X", cfg1, cfg2);

	return id;
}

int ads1292r_configure_eog(void)
{
	int ret;

	spi_send_cmd(ADS1292R_CMD_SDATAC);
	k_msleep(10);

	struct { uint8_t addr; uint8_t val; const char *name; } regs[] = {
		{ADS1292R_REG_CONFIG1,  0x01, "CONFIG1"},   /* 250 SPS (DR=001) */
		{ADS1292R_REG_CONFIG2,  0xA0, "CONFIG2"},   /* Internal ref */
		{ADS1292R_REG_LOFF,     0x10, "LOFF"},      /* default */
		{ADS1292R_REG_CH1SET,   0x10, "CH1SET"},    /* Gain 6x, normal input */
		{ADS1292R_REG_CH2SET,   0x10, "CH2SET"},    /* Gain 6x, normal input */
		{ADS1292R_REG_RLD_SENS, 0x23, "RLD_SENS"},  /* RLD on CH1 inputs */
		{ADS1292R_REG_RESP1,    0x02, "RESP1"},     /* default */
		{ADS1292R_REG_RESP2,    0x03, "RESP2"},     /* RLDREF_INT=1, RESP_CTRL=1 */
	};

	for (int i = 0; i < (int)(sizeof(regs)/sizeof(regs[0])); i++) {
		ret = spi_write_reg(regs[i].addr, regs[i].val);
		if (ret < 0) {
			LOG_ERR("Write %s failed: %d", regs[i].name, ret);
			return ret;
		}
		k_busy_wait(200);
		uint8_t rb = spi_read_reg(regs[i].addr);
		if (rb != regs[i].val) {
			LOG_WRN("%s readback mismatch: wrote 0x%02X read 0x%02X",
				regs[i].name, regs[i].val, rb);
		} else {
			LOG_INF("%s = 0x%02X OK", regs[i].name, rb);
		}
		k_msleep(5);
	}

	LOG_INF("ADS1292R configured for EOG (250 SPS, Gain 6x)");
	return 0;
}

int ads1292r_start(void)
{
	spi_send_cmd(ADS1292R_CMD_RDATAC);
	k_msleep(10);
	gpio_pin_set(gpio0_dev, ADS1292R_START_PIN, 1);
	LOG_INF("ADS1292R started");
	return 0;
}

int ads1292r_stop(void)
{
	gpio_pin_set(gpio0_dev, ADS1292R_START_PIN, 0);
	spi_send_cmd(ADS1292R_CMD_SDATAC);
	k_msleep(10);
	LOG_INF("ADS1292R stopped");
	return 0;
}

int ads1292r_read_data(struct ads1292r_data *data)
{
	uint8_t tx_buf[9] = {0};
	uint8_t rx_buf[9] = {0};

	struct spi_buf tx = {.buf = tx_buf, .len = 9};
	struct spi_buf_set tx_set = {.buffers = &tx, .count = 1};

	struct spi_buf rx = {.buf = rx_buf, .len = 9};
	struct spi_buf_set rx_set = {.buffers = &rx, .count = 1};

	cs_low();
	int ret = spi_transceive(spi_dev, &spi_cfg, &tx_set, &rx_set);
	cs_high();

	if (ret < 0) {
		return ret;
	}

	data->status = ((uint32_t)rx_buf[0] << 16) |
		       ((uint32_t)rx_buf[1] << 8) |
		       ((uint32_t)rx_buf[2]);

	int32_t ch1_raw = ((int32_t)rx_buf[3] << 16) |
			  ((int32_t)rx_buf[4] << 8) |
			  ((int32_t)rx_buf[5]);
	if (ch1_raw & 0x800000) ch1_raw |= 0xFF000000;
	data->ch1 = ch1_raw;

	int32_t ch2_raw = ((int32_t)rx_buf[6] << 16) |
			  ((int32_t)rx_buf[7] << 8) |
			  ((int32_t)rx_buf[8]);
	if (ch2_raw & 0x800000) ch2_raw |= 0xFF000000;
	data->ch2 = ch2_raw;

	return 0;
}

bool ads1292r_data_ready(void)
{
	return gpio_pin_get(gpio0_dev, ADS1292R_DRDY_PIN) == 0;
}
