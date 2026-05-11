/*
 * Copyright (c) 2018 Nordic Semiconductor ASA
 * SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
 */

#include <zephyr/types.h>
#include <zephyr/kernel.h>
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

#define MAIN_STACK_SIZE 4096   // 메인 함수용
#define DMIC_STACK_SIZE 8192   // 오디오 스레드용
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
#define MAX_SAMPLE_RATE  16000
#define SAMPLE_BIT_WIDTH 16
#define BYTES_PER_SAMPLE sizeof(int16_t)

// 100ms 단위 전송 
#define BLOCK_SIZE(_sample_rate, _number_of_channels) \
    (BYTES_PER_SAMPLE * (_sample_rate / 10) * _number_of_channels)

#define READ_TIMEOUT     1000
#define AUDIO_CHANNELS   1 
#define MAX_BLOCK_SIZE   BLOCK_SIZE(MAX_SAMPLE_RATE, AUDIO_CHANNELS)
#define BLOCK_COUNT      30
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

// --- 연결 시 고속 모드(2M PHY) 요청 ---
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


    // 2. 연결 간격 단축 요청 (Connection Interval)
    struct bt_le_conn_param conn_param = {
        .interval_min = 12, // 15ms (고정 ios 기준 최소)
        .interval_max = 12, // 15ms (고정)
        .latency = 0,
        .timeout = 400, //400 * 10ms = 4초동안 서로 아무 말이 없으면 연결 끊음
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

//이부분 다 빼기 nus flag...
static void on_nus_send_enabled(enum bt_nus_send_status status) {
    LOG_INF("NUS notifications %s", (status == BT_NUS_SEND_STATUS_ENABLED) ? "enabled" : "disabled");
    nus_notifications_enabled = (status == BT_NUS_SEND_STATUS_ENABLED);
}

static void bt_receive_cb(struct bt_conn *conn, const uint8_t *const data, uint16_t len) {
    LOG_INF("PRINT SUCCESS\n\n\n");
    // 1. 수신된 데이터를 저장할 임시 문자열 버퍼 (MTU 251 + Null 문자 1)
    char recv_buf[252]; 
    
    // 2. 버퍼 오버플로우 방지
    uint16_t copy_len = (len < sizeof(recv_buf) - 1) ? len : (sizeof(recv_buf) - 1);
    
    // 3. 데이터를 버퍼로 복사 및 문자열(\0) 처리
    memcpy(recv_buf, data, copy_len);
    recv_buf[copy_len] = '\0'; 

    // 4. 로그 출력(앱이 1024바이트를 보냈다면, 이 로그가 244바이트씩 끊겨서 여러 번 출력)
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

    LOG_INF("=== Board Booted. Starting Application... ===");
    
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
    //연결 완료되면 ad stop

    for (;;) {
        dk_set_led(RUN_STATUS_LED, (++blink_status) % 2);
        k_sleep(K_MSEC(RUN_LED_BLINK_INTERVAL));
    }
}


// --- DMIC 스레드 (16비트 원본 전송) ---
// --- DMIC 스레드 (모니터링 추가) ---
void dmic_thread(void)
{
    int ret;
    
    uint32_t total_blocks = 0;      // 처리한 블록 수
    int64_t last_print_time = k_uptime_get(); // 마지막 출력 시간

    LOG_INF("DMIC thread started");

    if (!device_is_ready(dmic_dev)) {
        LOG_ERR("DMIC device is NOT ready!");
        return; 
    }

    k_sem_take(&ble_init_ok, K_FOREVER);

    // [PDM 설정]
    stream.pcm_width = SAMPLE_BIT_WIDTH;
    stream.mem_slab = &mem_slab;
    cfg.io.min_pdm_clk_freq = 1000000;
    cfg.io.max_pdm_clk_freq = 4000000;
    cfg.io.min_pdm_clk_dc = 40;
    cfg.io.max_pdm_clk_dc = 60;
    cfg.streams = &stream;
    cfg.channel.req_num_streams = 1;
    cfg.channel.req_num_chan = AUDIO_CHANNELS;
    cfg.channel.req_chan_map_lo = dmic_build_channel_map(0, 0, PDM_CHAN_LEFT);
    cfg.streams[0].pcm_rate = MAX_SAMPLE_RATE;
    cfg.streams[0].block_size = BLOCK_SIZE(cfg.streams[0].pcm_rate, cfg.channel.req_num_chan);

    dmic_configure(dmic_dev, &cfg);
    
    //NRF_PDM->GAINL = 0x3C; // 왼쪽 채널 +10dB 증폭
    //NRF_PDM->GAINR = 0x3C; // 오른쪽 채널 +10dB 증폭
    // NRF_PDM->GAINL = 0x46; // 왼쪽 채널 +15dB 증폭
    // NRF_PDM->GAINR = 0x46; // 오른쪽 채널 +15dB 증폭
    NRF_PDM->GAINL = 0x50; // 왼쪽 채널 +20dB 증폭
    NRF_PDM->GAINR = 0x50; // 오른쪽 채널 +20dB 증폭
    
    dmic_trigger(dmic_dev, DMIC_TRIGGER_START);
    LOG_INF("DMIC started. Listening...");

    for (;;) {
        void *buffer;
        uint32_t size;

        // 1. 데이터 읽기
        ret = dmic_read(dmic_dev, 0, &buffer, &size, READ_TIMEOUT);
        if (ret < 0) {
            LOG_ERR("DMIC read failed: %d (Skipping...)", ret);
            continue;
        }

        total_blocks++; 

        // 2. BLE 전송 (라벨링 제거됨)
        if (current_conn && nus_notifications_enabled) {
            
            uint8_t *data_ptr = (uint8_t *)buffer;
            uint32_t bytes_sent = 0;
            
            // 최대 MTU 사이즈 (순수 데이터만 244바이트 꽉 채움)
            #define CHUNK_SIZE 244 

            // 타임아웃 설정
            int64_t send_start_time = k_uptime_get();

            while (bytes_sent < size) {
                // 100ms 지연 시 중단
                if (k_uptime_get() - send_start_time > 100) {
                    break;
                }

                // 남은 데이터 중 보낼 양 계산
                uint32_t chunk_len = MIN(CHUNK_SIZE, size - bytes_sent);

                // tx_buf 복사 없이 원본 포인터(data_ptr)를 바로 전송
                // 속도가 더 빠르고 메모리를 덜 씁니다.
                ret = bt_nus_send(current_conn, data_ptr, chunk_len);
                
                if (ret) {
                    // 전송 실패(큐 가득 참) 시 잠시 대기
                    k_sleep(K_MSEC(1)); 
                } else {
                    bytes_sent += chunk_len;
                    data_ptr += chunk_len;
                }
            }
        }
        
        // 메모리 반납 
        k_mem_slab_free(&mem_slab, buffer); 

        // [3. 디버그 로그 (1초 주기)]
        int64_t now = k_uptime_get();
        if (now - last_print_time >= 1000) {
            uint32_t free_slabs = k_mem_slab_num_free_get(&mem_slab);
            
            if (free_slabs < 5) {
                LOG_WRN("[Stats] WARNING: Low Memory! Free: %d/%d | TPS: %d", 
                        free_slabs, BLOCK_COUNT, total_blocks);
            } else {
                LOG_INF("[Stats] Stable. (TPS: %d) | Free: %d/%d", 
                        total_blocks, free_slabs, BLOCK_COUNT);
            }

            total_blocks = 0;
            last_print_time = now;
        }
    }
}

K_THREAD_DEFINE(dmic_thread_id, DMIC_STACK_SIZE, dmic_thread, NULL, NULL, NULL, 6, 0, 0);