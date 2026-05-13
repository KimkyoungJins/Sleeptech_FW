/**
 * ADS1292R SPI Driver Header
 *
 * Pin connections (XIAO BLE Sense - PCA10056 alternative pads):
 *   SCK   -> P1.13 (D8)
 *   MOSI  -> P1.15 (D10)
 *   MISO  -> P1.14 (D9)
 *   CS    -> P0.29 (D3)   manual GPIO
 *   DRDY  -> P0.03 (D1)
 *   START -> P0.04 (D4)
 *   PWDN  -> P0.28 (D2)
 */

#ifndef ADS1292R_H
#define ADS1292R_H

#include <zephyr/kernel.h>
#include <zephyr/device.h>

/* ===== ADS1292R Registers ===== */
#define ADS1292R_REG_ID         0x00
#define ADS1292R_REG_CONFIG1    0x01
#define ADS1292R_REG_CONFIG2    0x02
#define ADS1292R_REG_LOFF       0x03
#define ADS1292R_REG_CH1SET     0x04
#define ADS1292R_REG_CH2SET     0x05
#define ADS1292R_REG_RLD_SENS   0x06
#define ADS1292R_REG_LOFF_SENS  0x07
#define ADS1292R_REG_LOFF_STAT  0x08
#define ADS1292R_REG_RESP1      0x09
#define ADS1292R_REG_RESP2      0x0A
#define ADS1292R_REG_GPIO       0x0B

/* ===== ADS1292R Commands ===== */
#define ADS1292R_CMD_WAKEUP     0x02
#define ADS1292R_CMD_STANDBY    0x04
#define ADS1292R_CMD_RESET      0x06
#define ADS1292R_CMD_START      0x08
#define ADS1292R_CMD_STOP       0x0A
#define ADS1292R_CMD_RDATAC     0x10  /* Read Data Continuous */
#define ADS1292R_CMD_SDATAC     0x11  /* Stop Read Data Continuous */
#define ADS1292R_CMD_RDATA      0x12  /* Read Data Once */

/* Register read/write command helpers */
#define ADS1292R_CMD_RREG(addr)  (0x20 | (addr))  /* Read register */
#define ADS1292R_CMD_WREG(addr)  (0x40 | (addr))  /* Write register */

/* ===== GPIO Pin Definitions ===== */
#define ADS1292R_DRDY_PIN   3   /* P0.03 */
#define ADS1292R_START_PIN  4   /* P0.04 */
#define ADS1292R_PWDN_PIN   28  /* P0.28 */

/* ===== Expected Chip ID ===== */
#define ADS1292R_CHIP_ID    0x73  /* ADS1292R */
#define ADS1292_CHIP_ID     0x53  /* ADS1292 (without R) */

/* ===== Data Structure ===== */
struct ads1292r_data {
	int32_t ch1;    /* Channel 1 (LOC - left EOG) */
	int32_t ch2;    /* Channel 2 (ROC - right EOG) */
	uint32_t status; /* Status bits */
};

/* ===== API Functions ===== */

/**
 * Initialize ADS1292R (GPIO + SPI setup)
 * Returns 0 on success, negative on error
 */
int ads1292r_init(void);

/**
 * Read chip ID register to verify SPI communication
 * Returns chip ID (0x73 for ADS1292R)
 */
uint8_t ads1292r_read_id(void);

/**
 * Configure ADS1292R for EOG measurement
 * - 250 SPS sample rate
 * - Gain 6x
 * - Internal reference
 */
int ads1292r_configure_eog(void);

/**
 * Start continuous data conversion
 */
int ads1292r_start(void);

/**
 * Stop continuous data conversion
 */
int ads1292r_stop(void);

/**
 * Read one sample (2 channels + status)
 * Call this when DRDY goes low
 */
int ads1292r_read_data(struct ads1292r_data *data);

/**
 * Check if DRDY pin is low (data ready)
 */
bool ads1292r_data_ready(void);

#endif /* ADS1292R_H */
