/*
 * Copyright (c) 2018 Nordic Semiconductor ASA
 * SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
 */

#include <zephyr/types.h>
#include <zephyr/kernel.h>
#include <zephyr/usb/usb_device.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <soc.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <bluetooth/services/nus.h>
#include <dk_buttons_and_leds.h>
#include <zephyr/settings/settings.h>
#include <stdio.h>
#include <string.h>
#include <zephyr/logging/log.h>
#include <zephyr/audio/dmic.h> 

#define LOG_MODULE_NAME peripheral_uart
LOG_MODULE_REGISTER(LOG_MODULE_NAME);

#define STACKSIZE 4096 
#define PRIORITY 7

#define DEVICE_NAME CONFIG_BT_DEVICE_NAME
#define DEVICE_NAME_LEN (sizeof(DEVICE_NAME) - 1)
#define RUN_STATUS_LED DK_LED1
#define RUN_LED_BLINK_INTERVAL 1000
#define CON_STATUS_LED DK_LED2

static K_SEM_DEFINE(ble_init_ok, 0, 1);
static struct bt_conn *current_conn;
static struct k_work adv_work;
static bool nus_notifications_enabled = false;

// --- [설정] 16비트 음질 유지 ---
#define MAX_SAMPLE_RATE  12500
#define SAMPLE_BIT_WIDTH 16
#define BYTES_PER_SAMPLE sizeof(int16_t)

// 100ms 단위 전송 (안정성 최적값)
#define BLOCK_SIZE(_sample_rate, _number_of_channels) \
    (BYTES_PER_SAMPLE * (_sample_rate / 10) * _number_of_channels)
#define READ_TIMEOUT     1000
#define AUDIO_CHANNELS   1 
#define MAX_BLOCK_SIZE   BLOCK_SIZE(MAX_SAMPLE_RATE, AUDIO_CHANNELS)
#define BLOCK_COUNT      64
K_MEM_SLAB_DEFINE_STATIC(mem_slab, MAX_BLOCK_SIZE, BLOCK_COUNT, 4);

static const struct device *const dmic_dev = DEVICE_DT_GET(DT_NODELABEL(dmic_dev));
static struct dmic_cfg cfg;
static struct pcm_stream_cfg stream;

// --- BLE ---
static const struct bt_data ad[] = {
    BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
    BT_DATA(BT_DATA_NAME_COMPLETE, DEVICE_NAME, DEVICE_NAME_LEN),
};
static const struct bt_data sd[] = {
    BT_DATA_BYTES(BT_DATA_UUID128_ALL, BT_UUID_NUS_VAL),
};

static void adv_work_handler(struct k_work *work) {
    int err = bt_le_adv_start(BT_LE_ADV_CONN_FAST_2, ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd));
    if (err) LOG_ERR("Advertising failed (err %d)", err);
    else LOG_INF("Advertising successfully started");
}
static void advertising_start(void) { k_work_submit(&adv_work); }

// --- [핵심] 연결 시 고속 모드(2M PHY) 요청 함수 ---
static void connected(struct bt_conn *conn, uint8_t err) {
    char addr[BT_ADDR_LE_STR_LEN];
    if (err) { LOG_ERR("Connection failed (err 0x%02x)", err); return; }
    bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));
    LOG_INF("Connected %s", addr);
    current_conn = bt_conn_ref(conn);
    dk_set_led_on(CON_STATUS_LED);

    // 1. PHY 속도 2배 증가 요청 (1Mbps -> 2Mbps)
    const struct bt_conn_le_phy_param param = {
        .options = BT_CONN_LE_PHY_OPT_NONE,
        .pref_tx_phy = BT_GAP_LE_PHY_2M, 
        .pref_rx_phy = BT_GAP_LE_PHY_2M,
    };
    int phy_err = bt_conn_le_phy_update(current_conn, &param);
    if (phy_err) LOG_WRN("PHY update failed: %d", phy_err);
    else LOG_INF("Requested PHY Update to 2Mbps");

    // 2. 데이터 길이 확장(DLE)은 prj.conf 설정에 의해 자동 처리됨
    /* -------------------------------------------------------
     * 2. [추가됨] 연결 간격 단축 요청 (Connection Interval)
     * 16비트 데이터를 보내려면 폰과 최대한 자주(7.5ms) 대화해야 합니다.
     * ------------------------------------------------------- */
struct bt_le_conn_param conn_param = {
    .interval_min = 6, // 7.5ms (고정)
    .interval_max = 6, // 7.5ms (고정 - )
    .latency = 0,
    .timeout = 400,
};

    int int_err = bt_conn_le_param_update(current_conn, &conn_param);
    if (int_err) {
        LOG_WRN("Param update failed: %d", int_err);
    } else {
        LOG_INF("Param Update requested (7.5ms)");
    }


}

static void disconnected(struct bt_conn *conn, uint8_t reason) {
    LOG_INF("Disconnected (reason 0x%02x)", reason);
    if (current_conn) {
        bt_conn_unref(current_conn);
        current_conn = NULL;
        dk_set_led_off(CON_STATUS_LED);
        nus_notifications_enabled = false;
    }
}

static void on_nus_send_enabled(enum bt_nus_send_status status) {
    LOG_INF("NUS notifications %s", (status == BT_NUS_SEND_STATUS_ENABLED) ? "enabled" : "disabled");
    nus_notifications_enabled = (status == BT_NUS_SEND_STATUS_ENABLED);
}

static void bt_receive_cb(struct bt_conn *conn, const uint8_t *const data, uint16_t len) {
    LOG_INF("PRINT SUCCESS\n\n\n");
// 1. 수신된 데이터를 저장할 임시 문자열 버퍼 (MTU 251 + Null 문자 1)
    char recv_buf[252]; 
    
    // 2. 버퍼 오버플로우 방지 (혹시 모를 상황 대비)
    uint16_t copy_len = (len < sizeof(recv_buf) - 1) ? len : (sizeof(recv_buf) - 1);
    
    // 3. 데이터를 버퍼로 복사하고 문자열 끝(\0) 처리
    memcpy(recv_buf, data, copy_len);
    recv_buf[copy_len] = '\0'; // 문자열로 출력하기 위해 끝에 NULL 추가

    // 4. 로그 출력
    // 앱이 1024바이트를 보냈다면, 이 로그가 244바이트씩 끊겨서 여러 번 출력됩니다.
    LOG_INF("[RX from App] Length: %d, Data: %s", len, recv_buf);
}

static struct bt_nus_cb nus_cb = {
    .received = bt_receive_cb,
    .send_enabled = on_nus_send_enabled,
};

BT_CONN_CB_DEFINE(conn_callbacks) = {
    .connected = connected,
    .disconnected = disconnected,
};

// --- 메인 함수 ---
int main(void) {
    int blink_status = 0;
    int err = 0;
    
    dk_leds_init();
    err = bt_enable(NULL);
    if (err) return 0;
    LOG_INF("Bluetooth initialized");

    if (IS_ENABLED(CONFIG_SETTINGS)) settings_load();

    k_sem_give(&ble_init_ok);

    err = bt_nus_init(&nus_cb);
    if (err) return 0;

    k_work_init(&adv_work, adv_work_handler);
    advertising_start();

    for (;;) {
        dk_set_led(RUN_STATUS_LED, (++blink_status) % 2);
        k_sleep(K_MSEC(RUN_LED_BLINK_INTERVAL));
    }
}

#define CHUNK_LEN1 128
#define CHUNK_LEN2 1024
#define CHUNK_LEN3 2048
char data_ptr1[CHUNK_LEN1];
char data_ptr2[CHUNK_LEN2];
char data_ptr3[CHUNK_LEN3];

void fill_buffer_with_pattern(char *buf, size_t len) {
    for (size_t i = 0; i < len; i++) {
        // 0~25를 'a'~'z'로 변환하여 반복 저장
        buf[i] = 'a' + (i % 26);
    }
}

// --- DMIC 스레드 (16비트 원본 전송) ---
void dmic_thread(void)
{
    // int ret;
    // k_sem_take(&ble_init_ok, K_FOREVER);
    // LOG_INF("DMIC thread started");

    // if (!device_is_ready(dmic_dev)) return;

    // stream.pcm_width = SAMPLE_BIT_WIDTH;
    // stream.mem_slab = &mem_slab;
    // cfg.io.min_pdm_clk_freq = 1000000;
    // cfg.io.max_pdm_clk_freq = 3500000;
    // cfg.io.min_pdm_clk_dc = 40;
    // cfg.io.max_pdm_clk_dc = 60;
    // cfg.streams = &stream;
    // cfg.channel.req_num_streams = 1;
    // cfg.channel.req_num_chan = AUDIO_CHANNELS;
    // cfg.channel.req_chan_map_lo = dmic_build_channel_map(0, 0, PDM_CHAN_LEFT);
    // cfg.streams[0].pcm_rate = MAX_SAMPLE_RATE;
    // cfg.streams[0].block_size = BLOCK_SIZE(cfg.streams[0].pcm_rate, cfg.channel.req_num_chan);

    // dmic_configure(dmic_dev, &cfg);
    // dmic_trigger(dmic_dev, DMIC_TRIGGER_START);
    // LOG_INF("DMIC started. Listening...");

    // for (;;) {
    //     void *buffer;
    //     uint32_t size;

    //     // 1. 16비트 데이터 읽기 (2500 바이트)
    //     ret = dmic_read(dmic_dev, 0, &buffer, &size, READ_TIMEOUT);
    //     if (ret < 0) {
    //         LOG_ERR("DMIC read failed: %d", ret);
    //         continue;
    //     }

    //     // 2. BLE 전송 (Notify 켜졌을 때만)
    //     if (current_conn && nus_notifications_enabled) {
            
    //         uint8_t *data_ptr = (uint8_t *)buffer;
    //         uint32_t bytes_sent = 0;
            
    //         // 청크 사이즈: 안전한 128바이트 유지
    //         #define CHUNK_SIZE 244

    //         while (bytes_sent < size) {
    //             uint32_t chunk_len = MIN(CHUNK_SIZE, size - bytes_sent);
                
    //             ret = bt_nus_send(current_conn, data_ptr, chunk_len);
                
    //             if (ret) {
    //                 // 실패시 잠시 대기 (백프레셔)
    //                 LOG_WRN("Wait..."); 
    //                 k_sleep(K_MSEC(5)); // 대기 시간을 5ms로 줄여서 더 빨리 재시도
    //             } else {
    //                 bytes_sent += chunk_len;
    //                 data_ptr += chunk_len;
    //             }
    //         }
    //     }
    //     k_mem_slab_free(&mem_slab, buffer);
    // }

    #define MAX_PACKET_SIZE 244

    // 스레드 시작 시 데이터를 한 번 꽉 채웁니다.
    fill_buffer_with_pattern(data_ptr1, CHUNK_LEN1);
    fill_buffer_with_pattern(data_ptr2, CHUNK_LEN2);
    fill_buffer_with_pattern(data_ptr3, CHUNK_LEN3);

    LOG_INF("Test data initialized.");

    char *current_test_ptr = data_ptr1;
    size_t total_len = CHUNK_LEN1;

    int ret = 0;

    k_sleep(K_SECONDS(1));

    while (1) {
        
        if (current_conn && nus_notifications_enabled) {
            
            size_t offset = 0;
            
            // 데이터를 조각내어 전송하는 루프
            while (offset < total_len) {
                // 남은 데이터와 최대 패킷 크기 중 작은 것을 선택
                size_t chunk_size = total_len - offset;
                if (chunk_size > MAX_PACKET_SIZE) {
                    chunk_size = MAX_PACKET_SIZE;
                }

                // 조각난 데이터 전송
                // current_test_ptr + offset : 현재 보낼 위치
                ret = bt_nus_send(current_conn, current_test_ptr + offset, chunk_size);

                if (ret) {
                    // 전송 실패 시 (버퍼 가득 참 등) 잠시 대기 후 재시도
                    // offset을 증가시키지 않고 같은 데이터를 다시 시도하게 함
                    LOG_WRN("Send failed (err: %d), waiting...", ret);
                    k_sleep(K_MSEC(5)); // 짧게 대기
                } else {
                    // 전송 성공 시 다음 조각으로 이동
                    offset += chunk_size;
                }
            }
            LOG_INF("Sent total %d bytes complete", total_len);
        }
        k_sleep(K_SECONDS(1));
        //k_sleep(K_MSEC(500));   //1024:0.5초
        //k_sleep(K_MSEC(100));   //2048:0.1초
    }
}

K_THREAD_DEFINE(dmic_thread_id, STACKSIZE * 2, dmic_thread, NULL, NULL, NULL, 6, 0, 0);