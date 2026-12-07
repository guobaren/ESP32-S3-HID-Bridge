#include "uart1_link.h"


#include <inttypes.h>
#include <string.h>

#include "driver/uart.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "hal/uart_ll.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/portmacro.h"

#include "dual_proxy_runtime_config.h"
#include "dual_proxy_app.h"
#include "diag_stream.h"
#include "dual_status_led.h"
#include "hid_device_profile.h"
#include "link_recovery_logic.h"
#include "mouse_motion_smoother.h"
#include "uart1_vendor_queue_logic.h"
#include "usb_role_logic.h"

#define LINK_UART UART_NUM_1
#define LINK_TX_GPIO 17
#define LINK_RX_GPIO 18
#define LINK_BAUD 921600
#define LINK_RX_BUFFER_SIZE 16384
/* 溢出只丢弃并重同步，不再判链路故障；计数在统计行里暴露。 */
static volatile uint32_t s_rx_overflows;
/* UART 接收环里待处理字节数的峰值：应用队列为空但仍有残留移动时，
 * 积压就在这个环里（移动约 14 KB/s，卡住 100 ms 就能攒下上千字节旧报文）。 */
static volatile uint32_t s_rx_pending_peak;
/* 心跳（空闲帧）发送间隔峰值：用来判断"鼠标侧板是否真的被卡住"，以及卡多久。 */
static volatile uint32_t s_heartbeat_gap_peak_ms;
static volatile int64_t s_last_heartbeat_us;
/* 原始输入帧（移动）从入队到发出的停留峰值，单位微秒。 */
static volatile int64_t s_raw_tx_latency_peak_us;
#define LINK_TX_BUFFER_SIZE 4096
#define LINK_EVENT_QUEUE_LENGTH 128
/* 成功出队后按 waiting+1 估算深度：96..127 算近满，128 算满。 */
#define LINK_EVENT_QUEUE_NEAR_DEPTH 96U
#define LINK_BREAK_SUPPRESSION_US 250000U
#define LINK_BREAK_REARM_RETRY_US 10000U
/* 移动独占一个 128 槽队列；厂商/控制（含 PROFILE_ACK/ROLE_ACK）走另一条 128 槽队列。
 * 2026-09-27 按用户要求归位：此前 RAW_HID_INPUT 被归入 vendor 类别，导致移动与
 * HID++ 控制帧共用 s_vendor_tx_queue，与本段注释声明的"实体报文与厂商/控制报文
 * 各自 128 槽"不符。用户的判据是：厂商信息只在克隆完成之后才需要处理，与 Profile
 * 传输期在时间上错开，因此**厂商与 Profile 共用一条通道**即可，而 1 kHz 移动必须独占，
 * 避免与厂商突发互相挤占槽位。 */
#define LINK_TX_QUEUE_LENGTH 128
#define LINK_MOTION_QUEUE_LENGTH 128
/* 实体报文与厂商/控制报文各自 128 槽：移动（1 kHz）不再因为浅队列被大量丢弃，
 * 两条队列等长也避免一边满一边空造成的丢弃偏差。 */
#define LINK_SAFETY_QUEUE_LENGTH 128
#define LINK_SOFTWARE_QUEUE_LENGTH 128
#define LINK_VENDOR_QUEUE_LENGTH 128
#define LINK_RX_CHUNK_SIZE 128
/* 等待对端枚举物理鼠标期间，周期性打印一次“仍在等待”（不判失败、不红闪）。 */
#define LINK_WAITING_DEVICE_LOG_INTERVAL_US 10000000LL
#define LINK_TASK_PRIORITY 6
#define LINK_PERIOD_MS 250
/*
 * 对端静默判定阈值。原为 750 ms，但空闲心跳间隔是 250 ms——鼠标侧板只要被卡住
 * 3 个心跳周期（实测现场：每 10~20 秒就发生一次），P 就判定链路故障并拆掉克隆，
 * 随后再重建，用户实际感受到的是"每十几秒断一次、每次 1~2 秒"。放宽到 3 秒后，
 * 短暂卡顿不再引发拆卸；真正掉线只是晚 2 秒被发现（输入本来就已中断）。
 */
#define LINK_TIMEOUT_MS 3000
#define LINK_HELLO_LENGTH DUAL_LINK_HELLO_LENGTH
#define LINK_PING_LENGTH 4
#define LINK_STATS_PERIOD_US 5000000LL
#define LINK_PROFILE_FAIRNESS_LIMIT 8U
#define LINK_PROFILE_PHASE_BEGIN 0U
#define LINK_PROFILE_PHASE_CHUNK 1U
#define LINK_PROFILE_PHASE_COMMIT 2U
#define LINK_PROFILE_PHASE_IDLE 3U
#define LINK_FLOW_ACK_TIMEOUT_US LINK_PROFILE_STAGE_TIMEOUT_US
/* Profile 整份重传与 COMMIT 重放的次数上限（同一 transfer ID）。 */
#define LINK_PROFILE_RETRANSMIT_MAX 2U

_Static_assert(CONFIG_FREERTOS_HZ == DUAL_PROXY_REQUIRED_FREERTOS_HZ,
               "dual_proxy要求CONFIG_FREERTOS_HZ=1000");
_Static_assert(pdMS_TO_TICKS(1) == 1, "1ms必须正好折算为1 tick");

static const char *TAG = "dual_uart1";
static QueueHandle_t s_uart_event_queue;
static esp_timer_handle_t s_uart_break_rearm_timer;
static portMUX_TYPE s_uart_break_suppression_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_uart_break_suppression_active;
static uint32_t s_uart_break_seen;
static uint32_t s_uart_break_suppression_windows;
static uint32_t s_uart_break_rearms;
static uint32_t s_uart_break_suppression_failures;

typedef struct {
    volatile uint32_t received;
    volatile uint32_t rejected;
    volatile uint32_t dropped;
    volatile uint32_t peak;
} queue_metrics_t;

static queue_metrics_t s_tx_queue_metrics;
static queue_metrics_t s_motion_tx_queue_metrics;
static queue_metrics_t s_safety_tx_queue_metrics;
static queue_metrics_t s_software_tx_queue_metrics;
static queue_metrics_t s_vendor_tx_queue_metrics;
static volatile uint32_t s_uart_event_consumed;
static volatile uint32_t s_uart_event_overflow;
static volatile uint32_t s_uart_event_reset_dropped;
static volatile uint32_t s_uart_fifo_overflow_events;
static volatile uint32_t s_uart_buffer_full_events;
static volatile uint32_t s_uart_event_peak;
static volatile uint32_t s_uart_event_current;
static volatile uint32_t s_uart_event_waiting;

typedef enum {
    UART_EVENT_METRIC_DATA = 0,
    UART_EVENT_METRIC_FIFO_OVF,
    UART_EVENT_METRIC_BUFFER_FULL,
    UART_EVENT_METRIC_BREAK,
    UART_EVENT_METRIC_PARITY_ERR,
    UART_EVENT_METRIC_FRAME_ERR,
    UART_EVENT_METRIC_PATTERN_DET,
    UART_EVENT_METRIC_OTHER,
    UART_EVENT_METRIC_COUNT,
} uart_event_metric_type_t;

typedef struct {
    uint32_t type_count[UART_EVENT_METRIC_COUNT];
    uint32_t near_samples;
    uint32_t full_samples;
    uint32_t handle_samples;
    uint64_t handle_sum_us;
    uint64_t handle_max_us;
    uint32_t interval_samples;
    uint64_t interval_sum_us;
    uint64_t interval_max_us;
    uint32_t parse_samples;
    uint64_t parse_sum_us;
    uint64_t parse_max_us;
} uart_event_window_metrics_t;

static uart_event_window_metrics_t s_uart_event_window_metrics;
static portMUX_TYPE s_uart_event_metrics_mux = portMUX_INITIALIZER_UNLOCKED;

static const char *const s_uart_event_metric_names[UART_EVENT_METRIC_COUNT] = {
    "DATA", "FIFO_OVF", "BUFFER_FULL", "BREAK", "PARITY_ERR",
    "FRAME_ERR", "PATTERN_DET", "OTHER",
};

static void queue_metric_increment(volatile uint32_t *counter)
{
    __atomic_fetch_add(counter, 1U, __ATOMIC_RELAXED);
}

static void queue_metric_add(volatile uint32_t *counter, uint32_t amount)
{
    if (amount != 0U) {
        __atomic_fetch_add(counter, amount, __ATOMIC_RELAXED);
    }
}

static void queue_metric_observe_depth(queue_metrics_t *metrics,
                                       QueueHandle_t queue)
{
    if (queue == NULL) {
        return;
    }
    uint32_t peak = __atomic_load_n(&metrics->peak, __ATOMIC_RELAXED);
    const uint32_t depth = (uint32_t)uxQueueMessagesWaiting(queue);
    while (depth > peak && !__atomic_compare_exchange_n(
               &metrics->peak, &peak, depth, true,
               __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

static void queue_reset_count_dropped(QueueHandle_t queue,
                                      queue_metrics_t *metrics)
{
    if (queue != NULL) {
        queue_metric_add(&metrics->dropped,
                         (uint32_t)uxQueueMessagesWaiting(queue));
        xQueueReset(queue);
    }
}

static void uart_event_note_depth(uint32_t waiting_depth)
{
    const uint32_t depth = waiting_depth + 1U;
    __atomic_store_n(&s_uart_event_current, depth, __ATOMIC_RELAXED);
    __atomic_store_n(&s_uart_event_waiting, waiting_depth, __ATOMIC_RELAXED);
    uint32_t peak = __atomic_load_n(&s_uart_event_peak, __ATOMIC_RELAXED);
    while (depth > peak && !__atomic_compare_exchange_n(
               &s_uart_event_peak, &peak, depth, true,
               __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

static uart_event_metric_type_t uart_event_metric_type(uart_event_type_t type)
{
    switch (type) {
    case UART_DATA:
        return UART_EVENT_METRIC_DATA;
    case UART_FIFO_OVF:
        return UART_EVENT_METRIC_FIFO_OVF;
    case UART_BUFFER_FULL:
        return UART_EVENT_METRIC_BUFFER_FULL;
    case UART_BREAK:
        /* BREAK 只计入本板窗口统计，不编码成链路帧。 */
        return UART_EVENT_METRIC_BREAK;
    case UART_PARITY_ERR:
        return UART_EVENT_METRIC_PARITY_ERR;
    case UART_FRAME_ERR:
        return UART_EVENT_METRIC_FRAME_ERR;
    case UART_PATTERN_DET:
        return UART_EVENT_METRIC_PATTERN_DET;
    default:
        /* 包括当前 IDF 的 UART_DATA_BREAK、UART_WAKEUP 等未单列事件。 */
        return UART_EVENT_METRIC_OTHER;
    }
}

static void uart_event_record_metrics(uart_event_metric_type_t type,
                                      uint32_t waiting_depth,
                                      uint64_t handle_us,
                                      bool has_interval,
                                      uint64_t interval_us,
                                      bool has_parse_sample,
                                      uint64_t parse_us)
{
    taskENTER_CRITICAL(&s_uart_event_metrics_mux);
    ++s_uart_event_window_metrics.type_count[type];
    const uint32_t estimated_depth = waiting_depth + 1U;
    if (estimated_depth >= LINK_EVENT_QUEUE_NEAR_DEPTH &&
        estimated_depth < LINK_EVENT_QUEUE_LENGTH) {
        ++s_uart_event_window_metrics.near_samples;
    } else if (estimated_depth == LINK_EVENT_QUEUE_LENGTH) {
        ++s_uart_event_window_metrics.full_samples;
    }
    ++s_uart_event_window_metrics.handle_samples;
    s_uart_event_window_metrics.handle_sum_us += handle_us;
    if (handle_us > s_uart_event_window_metrics.handle_max_us) {
        s_uart_event_window_metrics.handle_max_us = handle_us;
    }
    if (has_interval) {
        ++s_uart_event_window_metrics.interval_samples;
        s_uart_event_window_metrics.interval_sum_us += interval_us;
        if (interval_us > s_uart_event_window_metrics.interval_max_us) {
            s_uart_event_window_metrics.interval_max_us = interval_us;
        }
    }
    if (has_parse_sample) {
        ++s_uart_event_window_metrics.parse_samples;
        s_uart_event_window_metrics.parse_sum_us += parse_us;
        if (parse_us > s_uart_event_window_metrics.parse_max_us) {
            s_uart_event_window_metrics.parse_max_us = parse_us;
        }
    }
    taskEXIT_CRITICAL(&s_uart_event_metrics_mux);
}

static void log_uart_event_window_metrics(void)
{
    uart_event_window_metrics_t metrics;
    uint32_t break_seen;
    uint32_t suppression_windows;
    uint32_t rearms;
    uint32_t suppression_failures;
    taskENTER_CRITICAL(&s_uart_event_metrics_mux);
    metrics = s_uart_event_window_metrics;
    memset(&s_uart_event_window_metrics, 0, sizeof(s_uart_event_window_metrics));
    taskEXIT_CRITICAL(&s_uart_event_metrics_mux);
    taskENTER_CRITICAL(&s_uart_break_suppression_mux);
    break_seen = s_uart_break_seen;
    suppression_windows = s_uart_break_suppression_windows;
    rearms = s_uart_break_rearms;
    suppression_failures = s_uart_break_suppression_failures;
    taskEXIT_CRITICAL(&s_uart_break_suppression_mux);

    ESP_LOGI(TAG, "U1EV queue current_est=%" PRIu32 " waiting=%" PRIu32
             " peak=%" PRIu32 " consumed=%" PRIu32 " overflow=%" PRIu32
             " reset_dropped=%" PRIu32 " driver_enqueue_dropped=unknown",
             __atomic_load_n(&s_uart_event_current, __ATOMIC_RELAXED),
             __atomic_load_n(&s_uart_event_waiting, __ATOMIC_RELAXED),
             __atomic_load_n(&s_uart_event_peak, __ATOMIC_RELAXED),
             __atomic_load_n(&s_uart_event_consumed, __ATOMIC_RELAXED),
             __atomic_load_n(&s_uart_event_overflow, __ATOMIC_RELAXED),
             __atomic_load_n(&s_uart_event_reset_dropped, __ATOMIC_RELAXED));
    ESP_LOGI(TAG, "U1EV pressure near_samples=%" PRIu32 " full_samples=%" PRIu32
             " near_est=%" PRIu32 "..%" PRIu32 " full_est=%" PRIu32,
             metrics.near_samples, metrics.full_samples,
             (uint32_t)LINK_EVENT_QUEUE_NEAR_DEPTH,
             (uint32_t)LINK_EVENT_QUEUE_LENGTH - 1U,
             (uint32_t)LINK_EVENT_QUEUE_LENGTH);
    ESP_LOGI(TAG, "U1EV break seen=%" PRIu32 " suppression_windows=%" PRIu32
             " rearms=%" PRIu32 " failures=%" PRIu32,
             break_seen, suppression_windows, rearms, suppression_failures);
    for (size_t index = 0; index < UART_EVENT_METRIC_COUNT; ++index) {
        ESP_LOGI(TAG, "U1EV type=%s n=%" PRIu32,
                 s_uart_event_metric_names[index], metrics.type_count[index]);
    }
    ESP_LOGI(TAG, "U1EV handle n=%" PRIu32 " sum_us=%" PRIu64 " max_us=%" PRIu64
             " avg_us=%" PRIu64,
             metrics.handle_samples, metrics.handle_sum_us, metrics.handle_max_us,
             metrics.handle_samples == 0U ? 0U :
                 metrics.handle_sum_us / metrics.handle_samples);
    ESP_LOGI(TAG, "U1EV interval n=%" PRIu32 " sum_us=%" PRIu64 " max_us=%" PRIu64
             " avg_us=%" PRIu64,
             metrics.interval_samples, metrics.interval_sum_us, metrics.interval_max_us,
             metrics.interval_samples == 0U ? 0U :
                 metrics.interval_sum_us / metrics.interval_samples);
    ESP_LOGI(TAG, "U1EV parse n=%" PRIu32 " sum_us=%" PRIu64 " max_us=%" PRIu64
             " avg_us=%" PRIu64,
             metrics.parse_samples, metrics.parse_sum_us, metrics.parse_max_us,
             metrics.parse_samples == 0U ? 0U :
                 metrics.parse_sum_us / metrics.parse_samples);
}

static bool uart_break_try_rearm(void)
{
    taskENTER_CRITICAL(&s_uart_break_suppression_mux);
    if (!s_uart_break_suppression_active) {
        taskEXIT_CRITICAL(&s_uart_break_suppression_mux);
        return true;
    }
    const esp_err_t result =
        uart_enable_intr_mask(LINK_UART, UART_INTR_BRK_DET);
    if (result == ESP_OK) {
        s_uart_break_suppression_active = false;
        ++s_uart_break_rearms;
    } else {
        ++s_uart_break_suppression_failures;
    }
    taskEXIT_CRITICAL(&s_uart_break_suppression_mux);
    return result == ESP_OK;
}

static void uart_break_schedule_retry(void)
{
    /* 保持 active 并用同一独立 timer 重试，避免一次失败后永久屏蔽。 */
    const esp_err_t result = esp_timer_start_once(s_uart_break_rearm_timer,
                                                  LINK_BREAK_REARM_RETRY_US);
    if (result != ESP_OK && result != ESP_ERR_INVALID_STATE) {
        /* timer 自身不可重新调度时再直接尝试恢复一次。 */
        taskENTER_CRITICAL(&s_uart_break_suppression_mux);
        ++s_uart_break_suppression_failures;
        taskEXIT_CRITICAL(&s_uart_break_suppression_mux);
        (void)uart_break_try_rearm();
    }
}

static void uart_break_rearm_timer_callback(void *argument)
{
    (void)argument;
    if (!uart_break_try_rearm()) {
        uart_break_schedule_retry();
    }
}

static void uart_break_note_and_suppress(void)
{
    bool start_suppression = false;
    taskENTER_CRITICAL(&s_uart_break_suppression_mux);
    ++s_uart_break_seen;
    if (!s_uart_break_suppression_active) {
        /* 先占位，避免同一突发中已排队的 BREAK 重复启动定时器。 */
        s_uart_break_suppression_active = true;
        start_suppression = true;
    }
    taskEXIT_CRITICAL(&s_uart_break_suppression_mux);
    if (!start_suppression) {
        return;
    }

    esp_err_t result = uart_disable_intr_mask(LINK_UART, UART_INTR_BRK_DET);
    if (result != ESP_OK) {
        taskENTER_CRITICAL(&s_uart_break_suppression_mux);
        s_uart_break_suppression_active = false;
        ++s_uart_break_suppression_failures;
        taskEXIT_CRITICAL(&s_uart_break_suppression_mux);
        return;
    }
    taskENTER_CRITICAL(&s_uart_break_suppression_mux);
    ++s_uart_break_suppression_windows;
    taskEXIT_CRITICAL(&s_uart_break_suppression_mux);

    result = esp_timer_start_once(s_uart_break_rearm_timer,
                                  LINK_BREAK_SUPPRESSION_US);
    if (result == ESP_OK) {
        return;
    }

    /* 定时器启动失败时立刻恢复 BREAK 检测，避免永久屏蔽该中断。 */
    taskENTER_CRITICAL(&s_uart_break_suppression_mux);
    ++s_uart_break_suppression_failures;
    taskEXIT_CRITICAL(&s_uart_break_suppression_mux);
    if (!uart_break_try_rearm()) {
        uart_break_schedule_retry();
    }
}

static void log_queue_metrics(const char *name, const queue_metrics_t *metrics)
{
    ESP_LOGI(TAG, "QUEUE name=%s received=%" PRIu32 " rejected=%" PRIu32
             " dropped=%" PRIu32 " peak=%" PRIu32,
             name,
             __atomic_load_n(&metrics->received, __ATOMIC_RELAXED),
             __atomic_load_n(&metrics->rejected, __ATOMIC_RELAXED),
             __atomic_load_n(&metrics->dropped, __ATOMIC_RELAXED),
             __atomic_load_n(&metrics->peak, __ATOMIC_RELAXED));
}

typedef struct {
    uint8_t type;
    uint8_t length;
    uint32_t vendor_input_session_generation;
    uint32_t vendor_control_session_generation;
    /* 入队时刻：测量"产生→发出"的发送侧停留时间（延迟定位）。 */
    int64_t enqueued_us;
    uint8_t payload[DUAL_PROXY_MAX_PAYLOAD];
} tx_item_t;

static volatile uint8_t s_role;
static volatile uint8_t s_peer_role;
static volatile uint8_t s_usb_state;
static uint8_t s_node_id[6];
static uint32_t s_generation;
static uint16_t s_next_sequence;
static uint16_t s_peer_last_sequence;
static bool s_peer_sequence_initialized;
/*
 * 帧级收发统计（2026-09-27 新增）：板间每一帧本来就带 16 位全局序号，接收侧也
 * 一直在用 `distance` 判新旧；这里把"缺口"累计下来，于是"链路上丢了多少帧"
 * 从推断变成可观测量。逐类型收发计数用于跨板对照：M 的 tx_move 应等于 P 的
 * rx_move（反之亦然）。两板各自打印同一行 `UART1帧统计`，由工具比对流入/流出。
 */
static uint32_t s_tx_type_count[256];
static uint32_t s_rx_type_count[256];
static uint32_t s_peer_seq_gap;         /* 累计缺口帧数（所有类型合计） */
static uint32_t s_peer_seq_gap_events;  /* 发生缺口的次数：区分零星与突发 */
static uint32_t s_peer_seq_gap_max;     /* 单次最大跳跃 */
static uint32_t s_peer_seq_back;        /* 重复或序号回退而被丢弃的帧数 */
static uint32_t s_peer_generation;
static bool s_peer_generation_initialized;
static volatile bool s_peer_online;
static int64_t s_last_peer_rx_us;
static uint32_t s_tx_count;
static uint32_t s_rx_count;
static uint32_t s_tx_physical_count;
static uint32_t s_rx_physical_count;
static uint32_t s_tx_software_count;
static uint32_t s_rx_software_count;
static uint32_t s_crc_or_frame_errors;
static uint32_t s_rx_bytes;
static uint32_t s_peer_silence_ms;
/* 对端超时后一次性抓取原始字节，用来区分“字节没到”和“字节到了但解析不出来”。 */
static volatile uint32_t s_raw_dump_budget;
static uint32_t s_rejected_peers;
/* 对端未上电时串回自身的帧计数（只统计，不打日志、不计入 reject）。 */
static uint32_t s_self_frames;
static volatile uint32_t s_tx_queue_current;
static volatile uint32_t s_tx_queue_peak;
static volatile uint32_t s_tx_queue_overflows;
static volatile uint32_t s_tx_queue_drops;
static volatile uint32_t s_tx_write_failures;
static QueueHandle_t s_tx_queue;
static QueueHandle_t s_motion_tx_queue;
static QueueHandle_t s_safety_tx_queue;
static QueueHandle_t s_software_tx_queue;
static QueueHandle_t s_vendor_tx_queue;
static TaskHandle_t s_rx_task;
static TaskHandle_t s_tx_task;
static dual_link_frame_callback_t s_frame_callback;
static dual_link_fault_callback_t s_fault_callback;
static volatile bool s_fault_in_progress;
static bool s_role_probe_requested;
static bool s_role_probe_rx_parked;
static bool s_role_probe_tx_parked;

/* 只在任务不持有锁、没有在途解析/发送时交出状态所有权。 */
static bool role_probe_checkpoint(bool transmitter)
{
    bool *parked = transmitter ? &s_role_probe_tx_parked : &s_role_probe_rx_parked;
    if (!__atomic_load_n(&s_role_probe_requested, __ATOMIC_ACQUIRE)) {
        return false;
    }
    __atomic_store_n(parked, true, __ATOMIC_RELEASE);
    while (__atomic_load_n(&s_role_probe_requested, __ATOMIC_ACQUIRE)) {
        vTaskDelay(1);
    }
    __atomic_store_n(parked, false, __ATOMIC_RELEASE);
    return true;
}
static uint8_t s_profile_buffers[2][HID_PROFILE_MAX_BLOB];
static uint8_t s_profile_active_buffer;
static uint32_t s_profile_length;
static uint32_t s_profile_crc32;
static uint32_t s_profile_transfer_id;
static uint32_t s_profile_offset;
static uint8_t s_profile_phase;
static bool s_profile_pending;
static volatile uint8_t s_peer_usb_state;
static uint32_t s_profile_peer_generation;
static bool s_profile_peer_generation_valid;
static int64_t s_profile_last_commit_us;
static uint8_t s_profile_motion_since_send;
static portMUX_TYPE s_profile_mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_profile_buffer_mutex;
static uint32_t s_profile_starts;
static uint32_t s_profile_chunks;
static uint32_t s_profile_commits;
static uint32_t s_profile_restarts;
static uint32_t s_profile_failures;
static volatile uint32_t s_motion_queue_overflows;
static volatile uint32_t s_motion_queue_drops;
static volatile uint32_t s_vendor_queue_overflows;
static volatile uint32_t s_vendor_queue_drops;
static uint32_t s_vendor_hid_session_generation = 1U;
static int64_t s_clone_ack_us;
static uint32_t s_vendor_control_session_generation = 1U;
static bool s_role_ack_logged;
/* P：本会话唯一一次 PROFILE_REQUEST 的事务状态。 */
static link_flow_t s_request_flow;
static volatile bool s_profile_request_cleanup_ready;
static bool s_profile_request_waiting_offer;
/*
 * M 明确回了 “已受理但在等物理鼠标”：P 保持等待，既不重放申请也不判失败，
 * 直到对端 usb_state 变成 HID_CONNECTED 或收到 OFFER。
 */
static bool s_profile_request_waiting_device;
static bool s_profile_request_offer_seen;
static int64_t s_profile_request_accepted_us;
static uint8_t s_request_offer_retries;
static uint32_t s_next_flow_id;
/* M：Profile 克隆提议的事务状态。 */
static link_flow_t s_offer_flow;
/* M：COMMIT 已发出，等待 P 的数据接收确认与最终挂载结果。 */
static link_flow_t s_commit_flow;
static bool s_profile_commit_receipt_seen;
static bool s_profile_waiting_host;
static int64_t s_profile_wait_host_last_probe_us;
static uint8_t s_profile_retransmit_attempts;
/* M：鼠标拔出清理屏障（同一事件有界重发）。 */
static link_flow_t s_gone_flow;
static uint8_t s_device_gone_reason;
static bool s_gone_completed_valid;
static bool s_gone_completed_accepted;
static uint32_t s_gone_completed_event_id;
static uint32_t s_gone_completed_peer_generation;
/* M：同一启动会话内的物理鼠标连接周期代号，只用于诊断绑定。 */
static uint32_t s_mouse_connection_id = 1U;
/* 本轮恢复计时起点：各阶段共用同一份 10 秒预算。 */
static int64_t s_recovery_started_us;
static uint32_t s_gone_retries;
static uint32_t s_gone_failures;
static uint32_t s_request_retries;
static uint32_t s_offer_retries;
static uint32_t s_commit_replays;
static uint32_t s_budget_exhausted;

static esp_err_t enqueue_item(uint8_t type, const uint8_t *payload, uint8_t length);
static bool send_status_frame(uint8_t type, const uint8_t *payload, uint8_t length);
static bool send_profile_commit_frame(void);

static uint32_t next_flow_id(void)
{
    uint32_t value = __atomic_add_fetch(&s_next_flow_id, 1U, __ATOMIC_RELAXED);
    if (value == 0U) {
        value = __atomic_add_fetch(&s_next_flow_id, 1U, __ATOMIC_RELAXED);
    }
    return value;
}

/* 清理屏障：QUEUED（受门控未发出）与 PENDING 都算未完成。 */
static bool device_gone_barrier_pending(void)
{
    return link_flow_queued(&s_gone_flow) || link_flow_pending(&s_gone_flow);
}

static bool device_gone_barrier_failed(void)
{
    return s_gone_flow.state == LINK_FLOW_FAILED;
}

/* 触发一次新的恢复流程计时；唤醒词是物理/会话事件，不是轮询。 */
static void recovery_note_trigger(int64_t now_us)
{
    s_recovery_started_us = now_us;
}

static int64_t recovery_stage_timeout(int64_t now_us, int64_t desired_us)
{
    return link_recovery_stage_timeout_us(s_recovery_started_us, now_us, desired_us);
}

/*
 * 低频事务日志：只在状态转移时打印，不记录高频鼠标帧。
 * 字段顺序固定，便于现场按 generation/event/flow/transfer ID 对齐两板。
 */
static void log_recovery(const char *stage, const char *detail)
{
    ESP_LOGW(TAG, "恢复事务[%s] role=%u gen=%" PRIu32 " peer_gen=%" PRIu32
             " conn=%" PRIu32 " event=%" PRIu32 " flow=%" PRIu32
             " transfer=%" PRIu32 " budget_left_ms=%" PRId64 " %s",
             stage, (unsigned)s_role, s_generation,
             s_peer_generation_initialized ? s_peer_generation : 0U,
             s_mouse_connection_id,
             s_gone_flow.id, s_request_flow.id != 0U ? s_request_flow.id :
                 (s_offer_flow.id != 0U ? s_offer_flow.id : s_commit_flow.id),
             s_profile_transfer_id,
             link_recovery_stage_timeout_us(
                 s_recovery_started_us, esp_timer_get_time(), LINK_RECOVERY_BUDGET_US) / 1000,
             detail != NULL ? detail : "");
}

static uint32_t read_u32_le(const uint8_t *value)
{
    return (uint32_t)value[0] |
        ((uint32_t)value[1] << 8) |
        ((uint32_t)value[2] << 16) |
        ((uint32_t)value[3] << 24);
}

static void write_u32_le(uint8_t *output, uint32_t value)
{
    output[0] = (uint8_t)value;
    output[1] = (uint8_t)(value >> 8);
    output[2] = (uint8_t)(value >> 16);
    output[3] = (uint8_t)(value >> 24);
}

static uint32_t vendor_hid_session_generation(void)
{
    return __atomic_load_n(&s_vendor_hid_session_generation, __ATOMIC_ACQUIRE);
}

void dual_uart1_cancel_vendor_hid_session(void)
{
    uint32_t current = vendor_hid_session_generation();
    while (true) {
        uint32_t next = current + 1U;
        if (next == 0U) {
            next = 1U;
        }
        if (__atomic_compare_exchange_n(&s_vendor_hid_session_generation,
                                        &current, next, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            break;
        }
    }
    dual_uart1_cancel_vendor_control_session();
}

void dual_uart1_cancel_vendor_control_session(void)
{
    uint32_t current = __atomic_load_n(&s_vendor_control_session_generation,
                                       __ATOMIC_ACQUIRE);
    while (true) {
        uint32_t next = current + 1U;
        if (next == 0U) {
            next = 1U;
        }
        if (__atomic_compare_exchange_n(&s_vendor_control_session_generation,
                                        &current, next, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return;
        }
    }
}

static bool send_tx_item(const tx_item_t *item)
{
    if (item != NULL && item->type == DUAL_MESSAGE_RAW_HID_INPUT &&
        item->enqueued_us != 0) {
        const int64_t residence = esp_timer_get_time() - item->enqueued_us;
        if (residence > s_raw_tx_latency_peak_us) {
            s_raw_tx_latency_peak_us = residence;
        }
    }
    if (item == NULL) {
        return false;
    }
    if (uart1_uses_vendor_input_generation(item->type) &&
        item->vendor_input_session_generation != vendor_hid_session_generation()) {
        ++s_vendor_queue_drops;
        return false;
    }
    if (uart1_uses_vendor_control_generation(item->type) &&
        item->vendor_control_session_generation != __atomic_load_n(
            &s_vendor_control_session_generation, __ATOMIC_ACQUIRE)) {
        ++s_vendor_queue_drops;
        return false;
    }
    return send_status_frame(item->type, item->payload, item->length);
}

static void update_tx_queue_metrics(void)
{
    UBaseType_t current = 0;
    if (s_tx_queue != NULL) {
        queue_metric_observe_depth(&s_tx_queue_metrics, s_tx_queue);
        current += uxQueueMessagesWaiting(s_tx_queue);
    }
    if (s_motion_tx_queue != NULL) {
        queue_metric_observe_depth(&s_motion_tx_queue_metrics, s_motion_tx_queue);
        current += uxQueueMessagesWaiting(s_motion_tx_queue);
    }
    if (s_safety_tx_queue != NULL) {
        queue_metric_observe_depth(&s_safety_tx_queue_metrics, s_safety_tx_queue);
        current += uxQueueMessagesWaiting(s_safety_tx_queue);
    }
    if (s_software_tx_queue != NULL) {
        queue_metric_observe_depth(&s_software_tx_queue_metrics, s_software_tx_queue);
        current += uxQueueMessagesWaiting(s_software_tx_queue);
    }
    if (s_vendor_tx_queue != NULL) {
        queue_metric_observe_depth(&s_vendor_tx_queue_metrics, s_vendor_tx_queue);
        current += uxQueueMessagesWaiting(s_vendor_tx_queue);
    }
    s_tx_queue_current = (uint32_t)current;
    if (s_tx_queue_current > s_tx_queue_peak) {
        s_tx_queue_peak = s_tx_queue_current;
    }
}

static void reset_tx_queues(void)
{
    queue_reset_count_dropped(s_tx_queue, &s_tx_queue_metrics);
    queue_reset_count_dropped(s_motion_tx_queue, &s_motion_tx_queue_metrics);
    queue_reset_count_dropped(s_safety_tx_queue, &s_safety_tx_queue_metrics);
    queue_reset_count_dropped(s_software_tx_queue, &s_software_tx_queue_metrics);
    queue_reset_count_dropped(s_vendor_tx_queue, &s_vendor_tx_queue_metrics);
    update_tx_queue_metrics();
}

static void notify_tx_task(void)
{
    if (s_tx_task != NULL) {
        xTaskNotifyGive(s_tx_task);
    }
}

static void queue_fault(void)
{
    /* Drop stale motion, then give the callback one chance to enqueue release. */
    if (s_fault_in_progress) {
        return;
    }
    s_fault_in_progress = true;
    reset_tx_queues();
    if (s_fault_callback != NULL) {
        s_fault_callback();
    }
    s_fault_in_progress = false;
}

static bool peer_sequence_is_new(uint16_t sequence)
{
    if (!s_peer_sequence_initialized) {
        s_peer_last_sequence = sequence;
        s_peer_sequence_initialized = true;
        return true;
    }
    const uint16_t distance = (uint16_t)(sequence - s_peer_last_sequence);
    if (distance == 0 || distance >= 0x8000U) {
        ++s_peer_seq_back;
        return false;
    }
    if (distance > 1U) {
        /* 中间缺号 = 链路上真的少了帧（16 位回绕已由上面的距离判断处理）。 */
        const uint32_t gap = (uint32_t)distance - 1U;
        s_peer_seq_gap += gap;
        ++s_peer_seq_gap_events;
        if (gap > s_peer_seq_gap_max) {
            s_peer_seq_gap_max = gap;
        }
    }
    s_peer_last_sequence = sequence;
    return true;
}

static bool accept_peer_frame(const dual_frame_t *frame)
{
    if (frame->type == DUAL_MESSAGE_LINK_HELLO) {
        if (!dual_role_hello_valid(frame->payload, frame->payload_length)) {
            ++s_crc_or_frame_errors;
            return false;
        }
        const uint8_t peer_role = frame->payload[0];
        if (peer_role > DUAL_ROLE_MOUSE_HOST) {
            ++s_rejected_peers;
            return false;
        }
        if (frame->payload[1] > DUAL_USB_STATE_ERROR) {
            ++s_rejected_peers;
            return false;
        }
        const uint8_t usb_role = frame->payload[DUAL_LINK_HELLO_USB_ROLE_OFFSET];
        if (usb_role != DUAL_ROLE_UNRESOLVED && usb_role != peer_role) {
            ++s_rejected_peers;
            return false;
        }
        /*
         * 对端未上电时它的 TX 是高阻，本板 TX 会串回自己的 RX，于是收到携带
         * 本机 node ID 的“自己的帧”。这类帧必须静默丢弃：既不算对端拒绝，
         * 也不打日志——否则每 250 ms 刷一条“拒绝UART1对端”，把 reject 计数
         * 和故障诊断全带偏（2026-09-25 曾据此误判为两板锁成同一角色）。
         */
        if (memcmp(&frame->payload[2], s_node_id, sizeof(s_node_id)) == 0) {
            ++s_self_frames;
            return false;
        }
        if (peer_role != DUAL_ROLE_UNRESOLVED &&
            s_role != DUAL_ROLE_UNRESOLVED && peer_role == s_role) {
            ++s_rejected_peers;
            ESP_LOGW(TAG, "拒绝UART1对端：相同角色 role=%u", (unsigned)s_role);
            return false;
        }
        const uint32_t peer_generation = read_u32_le(&frame->payload[8]);
        const bool had_peer_generation = s_peer_generation_initialized;
        const bool peer_generation_changed = !had_peer_generation ||
            peer_generation != s_peer_generation;
        const uint8_t previous_peer_usb_state = s_peer_usb_state;
        s_peer_role = peer_role;
        s_peer_usb_state = frame->payload[1];
        dual_status_led_set_peer_usb_ready(
            frame->payload[1] == DUAL_USB_STATE_HID_CONNECTED);
        /*
         * 对端报告物理 HID 已连上：此前“在等鼠标”的等待可以结束，恢复常规的
         * OFFER 等待（重放申请由 M 的 OFFER 或下一次超时推进）。
         */
        if (s_role == DUAL_ROLE_PC_DEVICE && s_profile_request_waiting_device &&
            frame->payload[1] == DUAL_USB_STATE_HID_CONNECTED &&
            previous_peer_usb_state != DUAL_USB_STATE_HID_CONNECTED) {
            taskENTER_CRITICAL(&s_profile_mux);
            s_profile_request_waiting_device = false;
            s_profile_request_waiting_offer = !s_profile_request_offer_seen;
            s_profile_request_accepted_us = esp_timer_get_time();
            s_request_offer_retries = 0;
            taskEXIT_CRITICAL(&s_profile_mux);
            ESP_LOGI(TAG, "鼠标侧已枚举到物理鼠标：结束等待，继续等配置提议");
        }
        const bool new_generation = !s_peer_online || peer_generation_changed;
        if (new_generation) {
            /* P must re-run its local USB teardown before requesting a Profile
             * from a genuinely new M session.  The first peer is covered by
             * start_pc_role()'s synchronous probe-device teardown. */
            if (s_role == DUAL_ROLE_PC_DEVICE && had_peer_generation &&
                peer_generation_changed) {
                s_profile_request_cleanup_ready = false;
            }
            if (s_role == DUAL_ROLE_MOUSE_HOST) {
                /* 新对端会话必须重新等本次 Profile 的匹配成功 ACK。 */
                dual_status_led_set_host_profile_ready(false);
            }
            dual_status_led_set_flow_error(false);
            s_role_ack_logged = false;
            s_peer_sequence_initialized = false;
            s_peer_generation = peer_generation;
            s_peer_generation_initialized = true;
            taskENTER_CRITICAL(&s_profile_mux);
            /* 对端新会话：所有绑定旧会话的事务一律作废，并重新开始计时。 */
            link_flow_reset(&s_request_flow);
            s_profile_request_waiting_offer = false;
            s_profile_request_waiting_device = false;
            s_profile_request_offer_seen = false;
            s_profile_request_accepted_us = 0;
            s_request_offer_retries = 0;
            link_flow_reset(&s_commit_flow);
            s_profile_waiting_host = false;
            s_profile_wait_host_last_probe_us = 0;
            s_profile_commit_receipt_seen = false;
            s_profile_retransmit_attempts = 0;
            if (s_role == DUAL_ROLE_MOUSE_HOST) {
                if (peer_generation_changed) {
                    /* P 已重启并发布新 generation；它的旧 USB 会话已消失，
                     * 旧 GONE 屏障不再适用于这个接收端会话。 */
                    link_flow_reset(&s_gone_flow);
                    s_gone_completed_valid = false;
                    s_gone_completed_accepted = false;
                    s_gone_completed_event_id = 0U;
                    s_gone_completed_peer_generation = 0U;
                } else if (device_gone_barrier_pending()) {
                    /* 同一 P 会话只是 UART 暂时离线，幂等重发同一 GONE。 */
                    link_flow_request_resend(&s_gone_flow);
                }
            }
            /* 新会话由 P 的一次 REQUEST 主动触发重新采集。旧会话未确认的
             * 缓存 Profile 不能自行 OFFER，否则会与 REQUEST 形成双克隆。 */
            link_flow_reset(&s_offer_flow);
            s_profile_pending = false;
            s_profile_phase = LINK_PROFILE_PHASE_IDLE;
            s_profile_offset = 0;
            s_profile_peer_generation_valid = false;
            s_profile_last_commit_us = 0;
            taskEXIT_CRITICAL(&s_profile_mux);
            recovery_note_trigger(esp_timer_get_time());
        }
        s_peer_online = true;
        s_last_peer_rx_us = esp_timer_get_time();
        dual_status_led_set_peer_connected(true);
        if (peer_role != DUAL_ROLE_UNRESOLVED && s_role != DUAL_ROLE_UNRESOLVED) {
            /* 此 ACK 只确认运行角色握手，不表示本板存在 USB；身份补全只看 usb_role。 */
            uint8_t ack[5] = {peer_role};
            write_u32_le(&ack[1], peer_generation);
            (void)enqueue_item(DUAL_MESSAGE_ROLE_ACK, ack, sizeof(ack));
        }
        /*
         * HELLO 同样来自对端的同一条序号流，必须在这里推进序号基准：它在本函数里
         * 早于通用序号检查就返回，若不推进，每次心跳（250 ms）消耗的序号都会让紧随
         * 其后的正常帧被记为"链路缺帧"，使 seq_gap 虚高（实测虚高量约为 beat 帧数的
         * 一半）。新会话场景是安全的：generation 变化时上面已把
         * s_peer_sequence_initialized 置 false，这里正好为新会话建立基准。
         */
        (void)peer_sequence_is_new(frame->sequence);
        return true;
    }
    if (!s_peer_online || !peer_sequence_is_new(frame->sequence)) {
        return false;
    }
    if (frame->type == DUAL_MESSAGE_LINK_PING &&
        (frame->payload_length != LINK_PING_LENGTH ||
         !s_peer_generation_initialized ||
         read_u32_le(frame->payload) != s_peer_generation)) {
        ++s_rejected_peers;
        return false;
    }
    s_last_peer_rx_us = esp_timer_get_time();
    if (s_role == DUAL_ROLE_PC_DEVICE &&
            (frame->type == DUAL_MESSAGE_PROFILE_OFFER ||
         frame->type == DUAL_MESSAGE_PROFILE_BEGIN ||
         frame->type == DUAL_MESSAGE_DEVICE_GONE)) {
        s_profile_request_cleanup_ready = false;
    }
    if (s_role == DUAL_ROLE_PC_DEVICE &&
        (frame->type == DUAL_MESSAGE_PROFILE_OFFER ||
         frame->type == DUAL_MESSAGE_PROFILE_BEGIN)) {
        /* OFFER/BEGIN 就是本次申请的结果：同一 flow 不再重放申请。 */
        taskENTER_CRITICAL(&s_profile_mux);
        s_profile_request_offer_seen = true;
        s_profile_request_waiting_offer = false;
        s_profile_request_waiting_device = false;
        s_request_offer_retries = 0;
        if (link_flow_incomplete(&s_request_flow)) {
            s_request_flow.state = LINK_FLOW_ACCEPTED;
            s_request_flow.resend_requested = false;
        }
        taskEXIT_CRITICAL(&s_profile_mux);
    }
    if (frame->type == DUAL_MESSAGE_PROFILE_ACK &&
        frame->payload_length == DUAL_LINK_PROFILE_ACK_LENGTH &&
        s_role == DUAL_ROLE_MOUSE_HOST) {
        const uint32_t transfer_id = read_u32_le(
            &frame->payload[DUAL_LINK_PROFILE_ACK_TRANSFER_ID_OFFSET]);
        const uint32_t crc32 = read_u32_le(
            &frame->payload[DUAL_LINK_PROFILE_ACK_CRC32_OFFSET]);
        const uint8_t status =
            frame->payload[DUAL_LINK_PROFILE_ACK_STATUS_OFFSET];
        const uint32_t recipient_generation = read_u32_le(
            &frame->payload[DUAL_LINK_PROFILE_ACK_RECIPIENT_GENERATION_OFFSET]);
        const uint32_t sender_generation = read_u32_le(
            &frame->payload[DUAL_LINK_PROFILE_ACK_SENDER_GENERATION_OFFSET]);
        bool matched = false;
        bool accepted = false;
        bool stale_session = false;
        bool repeated = false;
        bool success_after_failure = false;
        bool waiting_host_accepted = false;
        const bool wait_host = link_profile_ack_is_wait_host(status);
        const int64_t now_us = esp_timer_get_time();
        taskENTER_CRITICAL(&s_profile_mux);
        matched = link_profile_ack_is_for_session(
            recipient_generation, sender_generation, s_generation,
            s_peer_generation_initialized, s_peer_generation,
            transfer_id, crc32, s_profile_transfer_id, s_profile_crc32);
        /* 重复到达的同一确认只刷新 LED，不再重复更新状态或打印。 */
        /* 同一事务晚到的 NACK 必须能撤销先前的成功状态；仅成功 ACK 去重。 */
        repeated = matched && s_commit_flow.state == LINK_FLOW_ACCEPTED &&
            status == DUAL_PROFILE_ACK_STATUS_MOUNTED;
        /* 已收到终态 NACK 后，迟到的旧成功确认不能重新点亮 HID_CONNECTED。 */
        success_after_failure = matched && s_commit_flow.state == LINK_FLOW_FAILED &&
            (status == DUAL_PROFILE_ACK_STATUS_MOUNTED || wait_host);
        stale_session = !matched && transfer_id == s_profile_transfer_id &&
            s_profile_transfer_id != 0U;
        if (matched && !repeated && !success_after_failure) {
            accepted = status == DUAL_PROFILE_ACK_STATUS_MOUNTED;
            if (accepted) {
                (void)link_flow_ack(&s_commit_flow, true);
                s_profile_waiting_host = false;
                s_profile_wait_host_last_probe_us = 0;
                s_profile_pending = false;
                s_profile_commit_receipt_seen = false;
                s_profile_phase = LINK_PROFILE_PHASE_IDLE;
                s_profile_last_commit_us = now_us;
                s_profile_retransmit_attempts = 0;
            } else if (status == DUAL_PROFILE_ACK_STATUS_FAILED) {
                /* 不可克隆/挂载失败属于终态：不重试，明确终止本轮。 */
                s_commit_flow.state = LINK_FLOW_FAILED;
                s_profile_waiting_host = false;
                s_profile_wait_host_last_probe_us = 0;
                s_profile_pending = false;
                s_profile_commit_receipt_seen = false;
                s_profile_phase = LINK_PROFILE_PHASE_IDLE;
                s_profile_last_commit_us = 0;
            } else if (wait_host && link_flow_pending(&s_commit_flow)) {
                /* 已装好但电脑尚未枚举：暂停 COMMIT 重传预算，等真实挂载结果。 */
                s_profile_waiting_host = true;
                s_profile_wait_host_last_probe_us = now_us;
                s_commit_flow.resend_requested = false;
                waiting_host_accepted = true;
            } else if (wait_host) {
                /* 已终结或无活动 COMMIT 的迟到 WAIT_HOST 不得重开事务。 */
            } else {
                /* 未知状态按可重试处理：重放同一 transfer 的 COMMIT。 */
                link_flow_request_resend(&s_commit_flow);
            }
        }
        taskEXIT_CRITICAL(&s_profile_mux);
        if (matched && !repeated && !success_after_failure && waiting_host_accepted) {
            dual_status_led_set_flow_error(false);
            dual_uart1_set_usb_state(DUAL_USB_STATE_WAITING);
            ESP_LOGI(TAG, "Profile已在P侧安装，等待电脑枚举：transfer=%" PRIu32
                     " crc=%08" PRIX32, transfer_id, crc32);
            log_recovery("profile_wait_host", NULL);
        } else if (matched && !repeated && !success_after_failure && !wait_host) {
            dual_status_led_set_flow_error(!accepted);
            if (link_profile_ack_updates_hid_state(true, accepted)) {
                /* M 侧只有绑定当前活动传输的成功确认才能推进 HID 状态。 */
                __atomic_store_n(&s_clone_ack_us, esp_timer_get_time(), __ATOMIC_RELEASE);
                dual_uart1_set_usb_state(DUAL_USB_STATE_HID_CONNECTED);
                ESP_LOGI(TAG, "收到Profile %s：transfer=%" PRIu32 " crc=%08" PRIX32
                         " conn=%" PRIu32 "；本端HID状态更新为已连接",
                         "ACK", transfer_id, crc32, s_mouse_connection_id);
            } else {
                dual_uart1_set_usb_state(DUAL_USB_STATE_WAITING);
                ESP_LOGE(TAG, "收到Profile NACK：transfer=%" PRIu32 " crc=%08" PRIX32
                         " status=%u；终止本轮克隆", transfer_id, crc32, (unsigned)status);
            }
            log_recovery(accepted ? "profile_ack" : "profile_nack", NULL);
        } else if (repeated) {
            dual_status_led_set_flow_error(false);
        } else if (stale_session) {
            ESP_LOGW(TAG, "丢弃旧会话的Profile确认：transfer=%" PRIu32
                     " recipient=%" PRIu32 " sender=%" PRIu32,
                     transfer_id, recipient_generation, sender_generation);
        }
        return true;
    }
    if (frame->type == DUAL_MESSAGE_ROLE_ACK && frame->payload_length == 5U) {
        const uint8_t acknowledged_role = frame->payload[0];
        const uint32_t acknowledged_generation = read_u32_le(&frame->payload[1]);
        if (!s_role_ack_logged && acknowledged_role == s_role &&
            acknowledged_generation == s_generation) {
            s_role_ack_logged = true;
            ESP_LOGI(TAG, "对端已确认本板身份：role=%u generation=%" PRIu32,
                     (unsigned)s_role, s_generation);
            notify_tx_task();
        }
        return true;
    }
    if (frame->type == DUAL_MESSAGE_FLOW_ACK &&
        frame->payload_length == DUAL_LINK_FLOW_ACK_LENGTH) {
        const uint8_t acknowledged_type =
            frame->payload[DUAL_LINK_FLOW_ACK_TYPE_OFFSET];
        const uint32_t flow_id =
            read_u32_le(&frame->payload[DUAL_LINK_FLOW_ACK_FLOW_ID_OFFSET]);
        const uint8_t status =
            frame->payload[DUAL_LINK_FLOW_ACK_STATUS_OFFSET];
        const uint32_t recipient_generation = read_u32_le(
            &frame->payload[DUAL_LINK_FLOW_ACK_RECIPIENT_GENERATION_OFFSET]);
        const uint32_t sender_generation = read_u32_le(
            &frame->payload[DUAL_LINK_FLOW_ACK_SENDER_GENERATION_OFFSET]);
        if (recipient_generation != s_generation ||
            !s_peer_generation_initialized ||
            sender_generation != s_peer_generation) {
            ++s_rejected_peers;
            ESP_LOGW(TAG, "拒收确认帧：type=%02X flow=%" PRIu32
                     " target_generation=%" PRIu32 " local_generation=%" PRIu32
                     " sender_generation=%" PRIu32 " peer_generation=%" PRIu32,
                     acknowledged_type, flow_id, recipient_generation, s_generation,
                     sender_generation, s_peer_generation);
            return false;
        }
        if (acknowledged_type == DUAL_MESSAGE_PROFILE_REQUEST &&
            s_role == DUAL_ROLE_PC_DEVICE) {
            bool matched = false;
            bool accepted = false;
            bool waiting_device = false;
            bool duplicate = false;
            const int64_t now_us = esp_timer_get_time();
            taskENTER_CRITICAL(&s_profile_mux);
            matched = link_flow_matches(&s_request_flow,
                DUAL_MESSAGE_PROFILE_REQUEST, flow_id, sender_generation);
            /* 已接受事务的重复确认不再改变状态，也不再重复打印。 */
            duplicate = matched && link_flow_completed(&s_request_flow);
            if (matched && !duplicate) {
                waiting_device = status == DUAL_FLOW_STATUS_WAITING_DEVICE;
                accepted = status == DUAL_FLOW_STATUS_ACCEPTED || waiting_device;
                if (accepted) {
                    if (link_flow_pending(&s_request_flow)) {
                        (void)link_flow_ack(&s_request_flow, true);
                    } else {
                        /* 迟到确认：本轮申请已经放弃，但仍然接受这次受理。 */
                        s_request_flow.state = LINK_FLOW_ACCEPTED;
                        s_request_flow.resend_requested = false;
                    }
                    /*
                     * “已受理但在等物理鼠标”不该进入重放循环：M 会在鼠标到达后
                     * 主动发 OFFER，P 这边重放只会让 M 反复回同一条确认。
                     */
                    s_profile_request_waiting_device = waiting_device;
                    s_profile_request_waiting_offer =
                        !waiting_device && !s_profile_request_offer_seen;
                    s_profile_request_accepted_us = now_us;
                    s_request_offer_retries = 0;
                } else {
                    /* M 本轮无法受理：保留同一 flow 身份，按预算重放申请。 */
                    link_flow_request_resend(&s_request_flow);
                }
            }
            taskEXIT_CRITICAL(&s_profile_mux);
            if (matched && !duplicate) {
                dual_status_led_set_flow_error(!accepted);
                if (waiting_device) {
                    ESP_LOGW(TAG, "鼠标侧已受理申请但物理鼠标尚未枚举：保持等待，"
                             "不再重放也不再判失败；flow=%" PRIu32, flow_id);
                    log_recovery("request_waiting_device", NULL);
                } else if (accepted) {
                    ESP_LOGI(TAG, "Profile请求接收确认：flow=%" PRIu32 " status=%u",
                             flow_id, (unsigned)status);
                } else {
                    ++s_request_retries;
                    ESP_LOGW(TAG, "Profile请求被拒，按同一flow重试：flow=%" PRIu32,
                             flow_id);
                }
                log_recovery(accepted ? "request_accepted" : "request_nacked", NULL);
                notify_tx_task();
            }
        } else if (acknowledged_type == DUAL_MESSAGE_PROFILE_COMMIT &&
                   s_role == DUAL_ROLE_MOUSE_HOST) {
            bool matched = false;
            bool receipt_ok = false;
            bool duplicate = false;
            taskENTER_CRITICAL(&s_profile_mux);
            matched = link_flow_matches(&s_commit_flow,
                DUAL_MESSAGE_PROFILE_COMMIT, flow_id, sender_generation);
            duplicate = matched && s_commit_flow.state == LINK_FLOW_ACCEPTED;
            if (matched && !duplicate) {
                /* 数据接收确认只解除“等价重放”的一半；最终挂载结果仍要等
                 * PROFILE_ACK，因此事务继续 PENDING。 */
                receipt_ok = status == DUAL_FLOW_STATUS_ACCEPTED;
                s_profile_commit_receipt_seen = receipt_ok;
                if (!receipt_ok) {
                    link_flow_request_resend(&s_commit_flow);
                }
            }
            taskEXIT_CRITICAL(&s_profile_mux);
            if (matched && !duplicate) {
                dual_status_led_set_flow_error(!receipt_ok);
                ESP_LOGI(TAG, "Profile传输接收确认：transfer=%" PRIu32 " status=%u",
                         flow_id, (unsigned)status);
                log_recovery(receipt_ok ? "commit_accepted" : "commit_nacked", NULL);
                notify_tx_task();
            }
        } else if (acknowledged_type == DUAL_MESSAGE_PROFILE_OFFER &&
                   s_role == DUAL_ROLE_MOUSE_HOST) {
            bool matched = false;
            bool accepted = false;
            bool retry = false;
            bool duplicate = false;
            taskENTER_CRITICAL(&s_profile_mux);
            matched = link_flow_matches(&s_offer_flow,
                DUAL_MESSAGE_PROFILE_OFFER, flow_id, sender_generation);
            /* 已接受事务的重复确认不能让传输重新从头开始。 */
            duplicate = matched && s_offer_flow.state == LINK_FLOW_ACCEPTED;
            if (matched && !duplicate) {
                accepted = status == DUAL_FLOW_STATUS_ACCEPTED &&
                    dual_disconnect_barrier_allows_profile_offer(
                        device_gone_barrier_pending(),
                        device_gone_barrier_failed());
                if (accepted) {
                    s_offer_flow.state = LINK_FLOW_ACCEPTED;
                    s_offer_flow.resend_requested = false;
                    /* 清理确认已经到位：现在才允许发送 Profile 分片。 */
                    s_profile_pending = true;
                    s_profile_phase = LINK_PROFILE_PHASE_BEGIN;
                    s_profile_offset = 0;
                    s_profile_peer_generation_valid = false;
                } else {
                    /* P 清理失败或屏障未完成：保持克隆门关闭，同一事务有界重试。 */
                    link_flow_request_resend(&s_offer_flow);
                    retry = true;
                }
            }
            taskEXIT_CRITICAL(&s_profile_mux);
            if (matched && !duplicate) {
                dual_status_led_set_flow_error(!accepted);
                if (retry) {
                    ++s_offer_retries;
                    ESP_LOGW(TAG, "Profile提议未获接受，按同一flow重试：flow=%" PRIu32
                             " status=%u", flow_id, (unsigned)status);
                    log_recovery("offer_retry", NULL);
                } else {
                    ESP_LOGI(TAG, "Profile提议接收确认：flow=%" PRIu32 " status=%u",
                             flow_id, (unsigned)status);
                    log_recovery("offer_accepted", NULL);
                }
                notify_tx_task();
            } else if (duplicate) {
                /* 对端重复确认同一提议：只刷新 LED，不重启传输。 */
                dual_status_led_set_flow_error(false);
            }
        } else if (acknowledged_type == DUAL_MESSAGE_DEVICE_GONE &&
                   s_role == DUAL_ROLE_MOUSE_HOST) {
            bool matched = false;
            bool accepted = false;
            bool retry = false;
            bool revived = false;
            bool duplicate = false;
            taskENTER_CRITICAL(&s_profile_mux);
            matched = link_flow_matches(&s_gone_flow,
                DUAL_MESSAGE_DEVICE_GONE, flow_id, sender_generation);
            duplicate = matched && s_gone_flow.state == LINK_FLOW_ACCEPTED;
            if (matched && !duplicate) {
                accepted = status == DUAL_FLOW_STATUS_ACCEPTED;
                if (accepted) {
                    (void)link_flow_ack(&s_gone_flow, true);
                    s_gone_completed_valid = true;
                    s_gone_completed_accepted = true;
                    s_gone_completed_event_id = flow_id;
                    s_gone_completed_peer_generation = sender_generation;
                } else {
                    /* P 清理失败：保留同一 event 身份并安排有界重发，
                     * 不永久作废、也不拒绝同 generation 的后续恢复。 */
                    link_flow_request_resend(&s_gone_flow);
                    retry = true;
                }
            } else if (link_late_ack_matches_completed(
                           s_gone_completed_valid, s_gone_completed_peer_generation,
                           s_gone_completed_event_id, s_gone_completed_accepted,
                           sender_generation, flow_id) &&
                       status == DUAL_FLOW_STATUS_ACCEPTED) {
                /* 迟到的有效确认：本地一次等待截止不能让它永久失效。 */
                s_gone_completed_accepted = true;
                if (s_gone_flow.state == LINK_FLOW_FAILED) {
                    s_gone_flow.state = LINK_FLOW_ACCEPTED;
                    s_gone_flow.resend_requested = false;
                    revived = true;
                }
                matched = true;
                accepted = true;
            }
            taskEXIT_CRITICAL(&s_profile_mux);
            if (matched && !duplicate) {
                dual_status_led_set_flow_error(!accepted);
                if (retry) {
                    ++s_gone_failures;
                    ESP_LOGW(TAG, "鼠标拔出清理被拒，按同一event重试：event=%" PRIu32,
                             flow_id);
                    log_recovery("gone_retry", NULL);
                } else {
                    ESP_LOGI(TAG, "鼠标拔出清理确认：event=%" PRIu32 " status=%u%s",
                             flow_id, (unsigned)status,
                             revived ? "（迟到确认重新开放克隆门）" : "");
                    log_recovery(revived ? "gone_late_ack" : "gone_accepted", NULL);
                }
                notify_tx_task();
            } else if (duplicate) {
                dual_status_led_set_flow_error(false);
            }
        }
        return true;
    }
    return true;
}

static void on_link_frame(const dual_frame_t *frame, void *context)
{
    (void)context;
    const bool trace_flow = frame->type == DUAL_MESSAGE_PROFILE_REQUEST ||
        frame->type == DUAL_MESSAGE_PROFILE_OFFER ||
        frame->type == DUAL_MESSAGE_FLOW_ACK;
    if (trace_flow) {
        ESP_LOGI(TAG, "接收克隆控制帧：type=%02X seq=%u peer_online=%u peer_role=%u peer_generation=%" PRIu32,
                 frame->type, frame->sequence, s_peer_online, s_peer_role,
                 s_peer_generation);
    }
    if (!accept_peer_frame(frame)) {
        if (trace_flow) {
            ESP_LOGW(TAG, "拒收克隆控制帧：type=%02X seq=%u peer_seq=%u initialized=%u",
                     frame->type, frame->sequence, s_peer_last_sequence,
                     s_peer_sequence_initialized);
        }
        return;
    }
    ++s_rx_count;
    ++s_rx_type_count[frame->type];
    dual_diag_stream_record(DUAL_DIAG_SOURCE_UART1_RX, frame->type,
                            frame->payload, frame->payload_length);
    if (frame->type == DUAL_MESSAGE_PHYSICAL_MOUSE) {
        ++s_rx_physical_count;
    } else if (frame->type == DUAL_MESSAGE_SOFTWARE_MOUSE) {
        ++s_rx_software_count;
    }
    if (s_frame_callback != NULL) {
        s_frame_callback(frame);
    }
}

static esp_err_t enqueue_item(uint8_t type, const uint8_t *payload, uint8_t length)
{
    const bool safety = type == DUAL_MESSAGE_PHYSICAL_RELEASE ||
        type == DUAL_MESSAGE_SOFTWARE_RELEASE ||
        type == DUAL_MESSAGE_DEVICE_GONE ||
        type == DUAL_MESSAGE_FLOW_ACK ||
        type == DUAL_MESSAGE_VENDOR_SESSION_BEGIN ||
        type == DUAL_MESSAGE_VENDOR_SESSION_ACK;
    const bool software = type == DUAL_MESSAGE_SOFTWARE_MOUSE;
    /* 移动独占队列；厂商控制帧与 PROFILE_ACK/ROLE_ACK 共用另一条。
     * PHYSICAL_MOUSE（归一化实体报文，当前无活跃发送者）与 RAW_HID_INPUT 同属移动。 */
    const bool motion = type == DUAL_MESSAGE_RAW_HID_INPUT ||
        type == DUAL_MESSAGE_PHYSICAL_MOUSE;
    const bool vendor = type == DUAL_MESSAGE_HID_SET_REPORT ||
        type == DUAL_MESSAGE_HID_GET_REPORT_REQUEST ||
        type == DUAL_MESSAGE_HID_GET_REPORT_RESPONSE ||
        /* Vendor 控制请求/响应与厂商控制走同一条队列（用户 2026-09-27 指令）。 */
        type == DUAL_MESSAGE_VENDOR_CONTROL_REQUEST ||
        type == DUAL_MESSAGE_VENDOR_CONTROL_RESPONSE ||
        type == DUAL_MESSAGE_PROFILE_ACK ||
        type == DUAL_MESSAGE_ROLE_ACK;
    QueueHandle_t target = safety ? s_safety_tx_queue :
        software ? s_software_tx_queue :
        motion ? s_motion_tx_queue :
        vendor ? s_vendor_tx_queue : s_tx_queue;
    queue_metrics_t *target_metrics = safety ? &s_safety_tx_queue_metrics :
        software ? &s_software_tx_queue_metrics :
        motion ? &s_motion_tx_queue_metrics :
        vendor ? &s_vendor_tx_queue_metrics : &s_tx_queue_metrics;
    queue_metric_increment(&target_metrics->received);
    if (__atomic_load_n(&s_role_probe_requested, __ATOMIC_ACQUIRE) ||
        target == NULL || s_tx_queue == NULL || s_motion_tx_queue == NULL ||
        s_safety_tx_queue == NULL ||
        s_software_tx_queue == NULL || s_vendor_tx_queue == NULL ||
        length > DUAL_PROXY_MAX_PAYLOAD) {
        queue_metric_increment(&target_metrics->rejected);
        return ESP_ERR_INVALID_STATE;
    }

    tx_item_t item = {
        .type = type,
        .length = length,
        .enqueued_us = esp_timer_get_time(),
        .vendor_input_session_generation = uart1_uses_vendor_input_generation(type) ?
            vendor_hid_session_generation() : 0U,
        .vendor_control_session_generation = uart1_uses_vendor_control_generation(type) ?
            __atomic_load_n(&s_vendor_control_session_generation, __ATOMIC_ACQUIRE) : 0U,
    };
    if (length > 0 && payload != NULL) {
        memcpy(item.payload, payload, length);
    }
    if (xQueueSend(target, &item, 0) != pdTRUE) {
        ++s_tx_queue_overflows;
        const bool session_barrier = uart1_is_retryable_vendor_session_barrier(type);
        if (session_barrier) {
            /* BEGIN/ACK 可重试；绝不能借用release兜底而清空物理输入队列。 */
            queue_metric_increment(&s_safety_tx_queue_metrics.dropped);
            ++s_tx_queue_drops;
            return ESP_ERR_TIMEOUT;
        } else if (safety) {
            /* Preserve the newest release even if stale releases accumulated. */
            const UBaseType_t discarded = uxQueueMessagesWaiting(s_tx_queue) +
                uxQueueMessagesWaiting(s_safety_tx_queue);
            reset_tx_queues();
            s_tx_queue_drops += (uint32_t)discarded;
            if (xQueueSend(s_safety_tx_queue, &item, 0) != pdTRUE) {
                queue_metric_increment(&s_safety_tx_queue_metrics.dropped);
                ++s_tx_queue_drops;
            } else {
                queue_metric_observe_depth(&s_safety_tx_queue_metrics,
                                           s_safety_tx_queue);
            }
        } else if (software) {
            const UBaseType_t discarded = uxQueueMessagesWaiting(s_software_tx_queue);
            queue_reset_count_dropped(s_software_tx_queue,
                                      &s_software_tx_queue_metrics);
            queue_metric_increment(&s_software_tx_queue_metrics.dropped);
            s_tx_queue_drops += (uint32_t)discarded + 1U;
            const tx_item_t release = {
                .type = DUAL_MESSAGE_SOFTWARE_RELEASE,
                .length = 0,
            };
            queue_metric_increment(&s_safety_tx_queue_metrics.received);
            if (xQueueSend(s_safety_tx_queue, &release, 0) != pdTRUE) {
                queue_metric_increment(&s_safety_tx_queue_metrics.dropped);
                ++s_tx_queue_drops;
                queue_fault();
            } else {
                queue_metric_observe_depth(&s_safety_tx_queue_metrics,
                                           s_safety_tx_queue);
            }
        } else if (motion) {
            /* 移动队列满：只丢这一条移动；点击/释放走安全队列，不受影响。 */
            queue_metric_increment(&s_motion_tx_queue_metrics.dropped);
            ++s_motion_queue_overflows;
            ++s_motion_queue_drops;
        } else if (vendor) {
            queue_metric_increment(&s_vendor_tx_queue_metrics.dropped);
            ++s_vendor_queue_overflows;
            ++s_vendor_queue_drops;
        } else {
            queue_metric_increment(&s_tx_queue_metrics.dropped);
            ++s_tx_queue_drops;
            queue_fault();
        }
        update_tx_queue_metrics();
        notify_tx_task();
        return ESP_ERR_TIMEOUT;
    }
    queue_metric_observe_depth(target_metrics, target);
    update_tx_queue_metrics();
    notify_tx_task();
    return ESP_OK;
}

static bool send_status_frame(uint8_t type, const uint8_t *payload, uint8_t length)
{
    dual_frame_t frame = {
        .version = DUAL_PROXY_PROTOCOL_VERSION,
        .type = type,
        .sequence = s_next_sequence++,
        .payload_length = length,
    };
    if (length > 0) {
        memcpy(frame.payload, payload, length);
    }
    uint8_t serialized[9 + DUAL_PROXY_MAX_PAYLOAD];
    size_t serialized_length = 0;
    if (dual_frame_serialize(&frame, serialized, sizeof(serialized), &serialized_length) != ESP_OK) {
        return false;
    }
    if (uart_write_bytes(LINK_UART, serialized, serialized_length) == (int)serialized_length) {
        ++s_tx_count;
        ++s_tx_type_count[type];
        dual_diag_stream_record(DUAL_DIAG_SOURCE_UART1_TX, type, payload, length);
        if (type == DUAL_MESSAGE_PROFILE_REQUEST ||
            type == DUAL_MESSAGE_PROFILE_OFFER ||
            type == DUAL_MESSAGE_FLOW_ACK) {
            ESP_LOGI(TAG, "发送克隆控制帧：type=%02X seq=%u length=%u",
                     type, frame.sequence, length);
        }
        if (type == DUAL_MESSAGE_PHYSICAL_MOUSE) {
            ++s_tx_physical_count;
        } else if (type == DUAL_MESSAGE_SOFTWARE_MOUSE) {
            ++s_tx_software_count;
        }
        return true;
    } else {
        ++s_tx_write_failures;
        return false;
    }
}

/*
 * 重放同一 transfer 的 COMMIT。最终确认丢失时使用这条路径：
 * 电脑侧对同一 transfer 的重复 COMMIT 只补发结果，不会重新枚举 USB。
 */
static bool send_profile_commit_frame(void)
{
    uint32_t transfer_id;
    uint32_t total_length;
    uint32_t crc32;
    taskENTER_CRITICAL(&s_profile_mux);
    transfer_id = s_profile_transfer_id;
    total_length = s_profile_length;
    crc32 = s_profile_crc32;
    taskEXIT_CRITICAL(&s_profile_mux);
    if (transfer_id == 0U || total_length == 0U) {
        return false;
    }
    uint8_t payload[12];
    write_u32_le(&payload[0], transfer_id);
    write_u32_le(&payload[4], total_length);
    write_u32_le(&payload[8], crc32);
    if (!send_status_frame(DUAL_MESSAGE_PROFILE_COMMIT, payload, sizeof(payload))) {
        ++s_profile_failures;
        return false;
    }
    const int64_t now_us = esp_timer_get_time();
    taskENTER_CRITICAL(&s_profile_mux);
    s_commit_flow.peer_generation = s_peer_generation;
    link_flow_mark_sent(&s_commit_flow, now_us);
    taskEXIT_CRITICAL(&s_profile_mux);
    return true;
}

/* WAIT_HOST期间的幂等状态探测：同一COMMIT只让P重放状态，不重建安装事务。 */
static bool send_profile_commit_probe(void)
{
    uint32_t transfer_id;
    uint32_t total_length;
    uint32_t crc32;
    taskENTER_CRITICAL(&s_profile_mux);
    transfer_id = s_profile_transfer_id;
    total_length = s_profile_length;
    crc32 = s_profile_crc32;
    const bool waiting = s_profile_waiting_host && link_flow_pending(&s_commit_flow);
    taskEXIT_CRITICAL(&s_profile_mux);
    if (!waiting || transfer_id == 0U || total_length == 0U) {
        return false;
    }
    uint8_t payload[12];
    write_u32_le(&payload[0], transfer_id);
    write_u32_le(&payload[4], total_length);
    write_u32_le(&payload[8], crc32);
    return send_status_frame(DUAL_MESSAGE_PROFILE_COMMIT, payload, sizeof(payload));
}

static bool profile_stream_send_one(void)
{
    uint32_t transfer_id;
    uint32_t total_length;
    uint32_t crc32;
    uint32_t offset;
    uint8_t phase;
    uint8_t active_buffer;
    taskENTER_CRITICAL(&s_profile_mux);
    if (s_role != DUAL_ROLE_MOUSE_HOST || !s_profile_pending || !s_peer_online ||
        !dual_disconnect_barrier_allows_profile_offer(
            device_gone_barrier_pending(), device_gone_barrier_failed())) {
        taskEXIT_CRITICAL(&s_profile_mux);
        return false;
    }
    if (hid_profile_stream_needs_restart(
            s_profile_peer_generation_valid,
            s_profile_peer_generation,
            s_peer_generation)) {
        s_profile_peer_generation = s_peer_generation;
        s_profile_peer_generation_valid = true;
        s_profile_phase = LINK_PROFILE_PHASE_BEGIN;
        s_profile_offset = 0;
        ++s_profile_restarts;
    }
    transfer_id = s_profile_transfer_id;
    total_length = s_profile_length;
    crc32 = s_profile_crc32;
    offset = s_profile_offset;
    phase = s_profile_phase;
    active_buffer = s_profile_active_buffer;
    taskEXIT_CRITICAL(&s_profile_mux);

    uint8_t payload[DUAL_PROXY_MAX_PAYLOAD] = {0};
    uint8_t payload_length = 0;
    if (phase == LINK_PROFILE_PHASE_BEGIN) {
        write_u32_le(&payload[0], transfer_id);
        write_u32_le(&payload[4], total_length);
        write_u32_le(&payload[8], crc32);
        payload_length = 12;
    } else if (phase == LINK_PROFILE_PHASE_CHUNK) {
        if (offset >= total_length) {
            taskENTER_CRITICAL(&s_profile_mux);
            if (s_profile_pending && s_profile_transfer_id == transfer_id) {
                s_profile_phase = LINK_PROFILE_PHASE_COMMIT;
            }
            taskEXIT_CRITICAL(&s_profile_mux);
            return false;
        }
        const size_t chunk_length = (total_length - offset) < HID_PROFILE_MAX_CHUNK_DATA
            ? (size_t)(total_length - offset) : HID_PROFILE_MAX_CHUNK_DATA;
        write_u32_le(&payload[0], transfer_id);
        write_u32_le(&payload[4], offset);
        xSemaphoreTake(s_profile_buffer_mutex, portMAX_DELAY);
        taskENTER_CRITICAL(&s_profile_mux);
        if (!s_profile_pending || s_profile_transfer_id != transfer_id ||
            s_profile_active_buffer != active_buffer || s_profile_offset != offset) {
            taskEXIT_CRITICAL(&s_profile_mux);
            xSemaphoreGive(s_profile_buffer_mutex);
            return false;
        }
        memcpy(&payload[HID_PROFILE_FRAME_CHUNK_HEADER],
               &s_profile_buffers[active_buffer][offset], chunk_length);
        taskEXIT_CRITICAL(&s_profile_mux);
        xSemaphoreGive(s_profile_buffer_mutex);
        payload_length = (uint8_t)(HID_PROFILE_FRAME_CHUNK_HEADER + chunk_length);
    } else if (phase == LINK_PROFILE_PHASE_COMMIT) {
        write_u32_le(&payload[0], transfer_id);
        write_u32_le(&payload[4], total_length);
        write_u32_le(&payload[8], crc32);
        payload_length = 12;
    } else {
        return false;
    }

    if (phase == LINK_PROFILE_PHASE_COMMIT) {
        /* COMMIT 发出即开启“最终确认”事务：FLOW_ACK(COMMIT) 与 PROFILE_ACK
         * 都落在这一个事务上，超时只做等价重放，不重新采集。 */
        const int64_t commit_us = esp_timer_get_time();
        link_flow_start(&s_commit_flow, DUAL_MESSAGE_PROFILE_COMMIT, transfer_id,
                        commit_us, LINK_COMMIT_MAX_ATTEMPTS,
                        LINK_COMMIT_RETRY_INTERVAL_US,
                        recovery_stage_timeout(commit_us, LINK_COMMIT_STAGE_TIMEOUT_US));
        s_profile_waiting_host = false;
        s_profile_wait_host_last_probe_us = 0;
        s_commit_flow.peer_generation = s_peer_generation;
        s_profile_commit_receipt_seen = false;
        link_flow_mark_sent(&s_commit_flow, commit_us);
    }
    if (!send_status_frame(
            phase == LINK_PROFILE_PHASE_BEGIN ? DUAL_MESSAGE_PROFILE_BEGIN :
            phase == LINK_PROFILE_PHASE_CHUNK ? DUAL_MESSAGE_PROFILE_CHUNK :
            DUAL_MESSAGE_PROFILE_COMMIT,
            payload, payload_length)) {
        if (phase == LINK_PROFILE_PHASE_COMMIT) {
            taskENTER_CRITICAL(&s_profile_mux);
            s_commit_flow.state = LINK_FLOW_FAILED;
            s_profile_commit_receipt_seen = false;
            taskEXIT_CRITICAL(&s_profile_mux);
        }
        ++s_profile_failures;
        return false;
    }

    taskENTER_CRITICAL(&s_profile_mux);
    if (s_profile_pending && s_profile_transfer_id == transfer_id) {
        if (phase == LINK_PROFILE_PHASE_BEGIN) {
            s_profile_phase = LINK_PROFILE_PHASE_CHUNK;
            s_profile_offset = 0;
            ++s_profile_starts;
        } else if (phase == LINK_PROFILE_PHASE_CHUNK) {
            s_profile_offset += payload_length - HID_PROFILE_FRAME_CHUNK_HEADER;
            if (s_profile_offset >= s_profile_length) {
                s_profile_phase = LINK_PROFILE_PHASE_COMMIT;
            }
            ++s_profile_chunks;
        } else {
            s_profile_pending = false;
            s_profile_phase = LINK_PROFILE_PHASE_IDLE;
            s_profile_last_commit_us = esp_timer_get_time();
            ++s_profile_commits;
        }
    }
    taskEXIT_CRITICAL(&s_profile_mux);
    return true;
}

static void send_link_status(void)
{
    uint8_t hello[LINK_HELLO_LENGTH] = {0};
    hello[0] = s_role;
    hello[1] = s_usb_state;
    hello[DUAL_LINK_HELLO_USB_ROLE_OFFSET] = dual_proxy_usb_role_claim();
    memcpy(&hello[2], s_node_id, sizeof(s_node_id));
    write_u32_le(&hello[8], s_generation);
    send_status_frame(DUAL_MESSAGE_LINK_HELLO, hello, sizeof(hello));

    uint8_t ping[LINK_PING_LENGTH] = {0};
    write_u32_le(ping, s_generation);
    /*
     * 记录心跳间隔峰值：对端（P）按静默超时判故障，所以"本端被卡多久"决定了
     * 会不会被误判成掉线。这里统计两次心跳之间的最大间隔，用于区分
     * "链路真断" 与 "本端任务被饿住"。
     */
    const int64_t ping_now_us = esp_timer_get_time();
    if (s_last_heartbeat_us != 0) {
        const uint32_t gap_ms = (uint32_t)((ping_now_us - s_last_heartbeat_us) / 1000);
        if (gap_ms > s_heartbeat_gap_peak_ms) {
            s_heartbeat_gap_peak_ms = gap_ms;
        }
    }
    s_last_heartbeat_us = ping_now_us;
    send_status_frame(DUAL_MESSAGE_LINK_PING, ping, sizeof(ping));
}

static bool tx_queues_have_items(void)
{
    return (s_safety_tx_queue != NULL && uxQueueMessagesWaiting(s_safety_tx_queue) > 0) ||
        (s_tx_queue != NULL && uxQueueMessagesWaiting(s_tx_queue) > 0) ||
        (s_motion_tx_queue != NULL && uxQueueMessagesWaiting(s_motion_tx_queue) > 0) ||
        (s_software_tx_queue != NULL && uxQueueMessagesWaiting(s_software_tx_queue) > 0) ||
        (s_vendor_tx_queue != NULL && uxQueueMessagesWaiting(s_vendor_tx_queue) > 0);
}

static void link_tx_task(void *argument)
{
    (void)argument;
    int64_t last_status_us = 0;
    int64_t last_summary_us = 0;
    uint32_t last_tx_physical = 0;
    uint32_t last_rx_physical = 0;
    uint32_t last_tx_software = 0;
    uint32_t last_rx_software = 0;
    uint8_t vendor_turn = 0;
    while (true) {
        if (role_probe_checkpoint(true)) {
            last_status_us = 0;
            continue;
        }
        const int64_t now_us = esp_timer_get_time();
        /*
         * Only an empty pair of queues may enter the heartbeat wait.  If a
         * producer races this check, its notification is retained by the
         * counting task notification and the take returns immediately.
         * 未完成的事务（含重发窗口）同样视为有待办工作，不能睡过去。
         */
        bool profile_pending = false;
        bool gone_due = false;
        bool offer_due = false;
        bool commit_due = false;
        bool request_due = false;
        bool waiting_offer_due = false;
        taskENTER_CRITICAL(&s_profile_mux);
        profile_pending = s_role == DUAL_ROLE_MOUSE_HOST && s_profile_pending &&
            s_peer_online && dual_disconnect_barrier_allows_profile_offer(
                device_gone_barrier_pending(), device_gone_barrier_failed());
        const bool peer_ready_for_flow = s_peer_online && s_role_ack_logged &&
            s_peer_role == DUAL_ROLE_PC_DEVICE;
        gone_due = s_role == DUAL_ROLE_MOUSE_HOST && peer_ready_for_flow &&
            link_flow_action_due(&s_gone_flow, now_us);
        offer_due = s_role == DUAL_ROLE_MOUSE_HOST && peer_ready_for_flow &&
            link_flow_action_due(&s_offer_flow, now_us) &&
            dual_disconnect_barrier_allows_profile_offer(
                device_gone_barrier_pending(), device_gone_barrier_failed());
        commit_due = s_role == DUAL_ROLE_MOUSE_HOST && s_peer_online &&
            link_flow_action_due(&s_commit_flow, now_us);
        const bool request_completed = link_flow_completed(&s_request_flow) ||
            s_request_flow.state == LINK_FLOW_FAILED;
        request_due = s_role == DUAL_ROLE_PC_DEVICE &&
            s_peer_role == DUAL_ROLE_MOUSE_HOST && s_peer_online &&
            (link_flow_incomplete(&s_request_flow) ?
                link_flow_action_due(&s_request_flow, now_us) :
                dual_profile_request_may_send(
                    s_role, s_peer_online, s_role_ack_logged,
                    s_profile_request_cleanup_ready, false, request_completed));
        waiting_offer_due = s_role == DUAL_ROLE_PC_DEVICE && s_peer_online &&
            s_profile_request_waiting_offer && s_profile_request_accepted_us != 0 &&
            now_us - s_profile_request_accepted_us >= LINK_FLOW_RETRY_INTERVAL_US;
        taskEXIT_CRITICAL(&s_profile_mux);
        const bool tx_work_pending = tx_queues_have_items() || profile_pending ||
            gone_due || offer_due || commit_due || request_due || waiting_offer_due;
        if (dual_proxy_link_should_wait_for_notification(tx_work_pending)) {
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(LINK_PERIOD_MS));
        }

        /* ---------- 鼠标拔出清理屏障：同一 event 有界重发 ---------- */
        bool send_device_gone = false;
        bool gone_give_up = false;
        bool gone_was_retry = false;
        uint32_t gone_event_id = 0;
        uint8_t device_gone[DUAL_LINK_DEVICE_GONE_LENGTH] = {0};
        taskENTER_CRITICAL(&s_profile_mux);
        if (s_role == DUAL_ROLE_MOUSE_HOST && peer_ready_for_flow) {
            const link_flow_action_t action = link_flow_poll(&s_gone_flow, now_us);
            if (action == LINK_FLOW_ACTION_SEND || action == LINK_FLOW_ACTION_RESEND) {
                gone_was_retry = action == LINK_FLOW_ACTION_RESEND;
                s_gone_flow.peer_generation = s_peer_generation;
                gone_event_id = s_gone_flow.id;
                write_u32_le(
                    &device_gone[DUAL_LINK_DEVICE_GONE_SENDER_GENERATION_OFFSET],
                    s_generation);
                write_u32_le(
                    &device_gone[DUAL_LINK_DEVICE_GONE_TARGET_GENERATION_OFFSET],
                    s_peer_generation);
                write_u32_le(
                    &device_gone[DUAL_LINK_DEVICE_GONE_EVENT_ID_OFFSET],
                    s_gone_flow.id);
                device_gone[DUAL_LINK_DEVICE_GONE_REASON_OFFSET] =
                    s_device_gone_reason;
                link_flow_mark_sent(&s_gone_flow, now_us);
                if (gone_was_retry) {
                    ++s_gone_retries;
                }
                send_device_gone = true;
            } else if (action == LINK_FLOW_ACTION_GIVE_UP) {
                s_gone_flow.state = LINK_FLOW_FAILED;
                s_gone_completed_valid = true;
                s_gone_completed_accepted = false;
                s_gone_completed_event_id = s_gone_flow.id;
                s_gone_completed_peer_generation = s_gone_flow.peer_generation;
                gone_event_id = s_gone_flow.id;
                gone_give_up = true;
            }
        }
        taskEXIT_CRITICAL(&s_profile_mux);
        if (send_device_gone && send_status_frame(
                DUAL_MESSAGE_DEVICE_GONE, device_gone, sizeof(device_gone))) {
            ESP_LOGW(TAG, "发送鼠标拔出清理屏障：event=%" PRIu32
                     " peer_generation=%" PRIu32 " attempt=%u",
                     gone_event_id,
                     read_u32_le(&device_gone[
                         DUAL_LINK_DEVICE_GONE_TARGET_GENERATION_OFFSET]),
                     (unsigned)s_gone_flow.attempts);
            log_recovery(gone_was_retry ? "gone_resend" : "gone_sent", NULL);
        } else if (send_device_gone) {
            taskENTER_CRITICAL(&s_profile_mux);
            s_gone_flow.state = LINK_FLOW_FAILED;
            s_gone_completed_valid = true;
            s_gone_completed_accepted = false;
            s_gone_completed_event_id = gone_event_id;
            s_gone_completed_peer_generation = s_gone_flow.peer_generation;
            taskEXIT_CRITICAL(&s_profile_mux);
            dual_status_led_set_flow_error(true);
            ESP_LOGE(TAG, "鼠标拔出清理屏障发送失败，停止克隆");
        }
        if (gone_give_up) {
            dual_status_led_set_flow_error(true);
            ++s_gone_failures;
            const bool exhausted =
                link_recovery_budget_exhausted(s_recovery_started_us, now_us);
            if (exhausted) {
                ++s_budget_exhausted;
            }
            ESP_LOGE(TAG, "鼠标拔出清理屏障在预算内未获确认，停止克隆：event=%" PRIu32
                     " attempts=%u", gone_event_id, (unsigned)s_gone_flow.attempts);
            log_recovery("gone_give_up",
                         exhausted ? "budget_exhausted" : "retry_exhausted");
        }

        /* ---------- P 侧：唯一一次 Profile 申请（同一 flow 有界重放） ---------- */
        if (s_role == DUAL_ROLE_PC_DEVICE && s_peer_role == DUAL_ROLE_MOUSE_HOST &&
            s_peer_online) {
            bool send_request = false;
            bool start_request = false;
            bool request_give_up = false;
            uint32_t request_flow_id = 0;
            taskENTER_CRITICAL(&s_profile_mux);
            if (link_flow_incomplete(&s_request_flow)) {
                const link_flow_action_t action = link_flow_poll(&s_request_flow, now_us);
                if (action == LINK_FLOW_ACTION_SEND ||
                    action == LINK_FLOW_ACTION_RESEND) {
                    request_flow_id = s_request_flow.id;
                    s_request_flow.peer_generation = s_peer_generation;
                    if (action == LINK_FLOW_ACTION_RESEND) {
                        ++s_request_retries;
                    }
                    link_flow_mark_sent(&s_request_flow, now_us);
                    send_request = true;
                } else if (action == LINK_FLOW_ACTION_GIVE_UP) {
                    s_request_flow.state = LINK_FLOW_FAILED;
                    request_give_up = true;
                }
            } else if (dual_profile_request_may_send(
                           s_role, s_peer_online, s_role_ack_logged,
                           s_profile_request_cleanup_ready, false,
                           link_flow_completed(&s_request_flow) ||
                               s_request_flow.state == LINK_FLOW_FAILED)) {
                request_flow_id = next_flow_id();
                link_flow_start(&s_request_flow, DUAL_MESSAGE_PROFILE_REQUEST,
                                request_flow_id, now_us, LINK_FLOW_MAX_ATTEMPTS,
                                LINK_FLOW_RETRY_INTERVAL_US,
                                recovery_stage_timeout(now_us, LINK_FLOW_ACK_TIMEOUT_US));
                s_request_flow.peer_generation = s_peer_generation;
                s_profile_request_offer_seen = false;
                s_profile_request_waiting_offer = false;
                s_request_offer_retries = 0;
                recovery_note_trigger(now_us);
                link_flow_mark_sent(&s_request_flow, now_us);
                send_request = true;
                start_request = true;
            }
            taskEXIT_CRITICAL(&s_profile_mux);
            if (send_request) {
                uint8_t request[DUAL_LINK_PROFILE_REQUEST_LENGTH];
                write_u32_le(&request[0], s_generation);
                write_u32_le(&request[4], request_flow_id);
                if (send_status_frame(DUAL_MESSAGE_PROFILE_REQUEST,
                                      request, sizeof(request))) {
                    ESP_LOGI(TAG, "发送Profile获取申请：flow=%" PRIu32 " attempt=%u",
                             request_flow_id, (unsigned)s_request_flow.attempts);
                    log_recovery(start_request ? "request_sent" : "request_resend",
                                 NULL);
                } else {
                    taskENTER_CRITICAL(&s_profile_mux);
                    s_request_flow.state = LINK_FLOW_FAILED;
                    taskEXIT_CRITICAL(&s_profile_mux);
                    dual_status_led_set_flow_error(true);
                    ESP_LOGE(TAG, "Profile获取申请无法发出：flow=%" PRIu32,
                             request_flow_id);
                }
            }
            if (request_give_up) {
                dual_status_led_set_flow_error(true);
                ESP_LOGE(TAG, "Profile获取申请在预算内未获接收确认：flow=%" PRIu32,
                         s_request_flow.id);
                log_recovery("request_give_up", NULL);
            }
        }

        /* 申请已被受理但迟迟没有 OFFER：按同一 flow 重放申请，
         * M 侧按 flow ID 去重，不会重复采集。
         * 例外：M 明确回了“在等物理鼠标”，此时重放没有意义（M 只有在鼠标
         * 到达后才会发 OFFER），因此保持等待、不重放也不判失败。 */
        if (s_peer_online && s_profile_request_waiting_device &&
            s_profile_request_accepted_us != 0 &&
            now_us - s_profile_request_accepted_us >= LINK_WAITING_DEVICE_LOG_INTERVAL_US) {
            s_profile_request_accepted_us = now_us;
            ESP_LOGW(TAG, "仍在等待鼠标侧枚举物理鼠标：flow=%" PRIu32
                     " 已等待=%" PRId64 "ms（不判失败，鼠标到达后由 OFFER 推进）",
                     s_request_flow.id,
                     (now_us - s_recovery_started_us) / 1000);
        }
        if (s_peer_online && s_profile_request_waiting_offer &&
            !s_profile_request_waiting_device &&
            s_profile_request_accepted_us != 0 &&
            now_us - s_profile_request_accepted_us >= LINK_FLOW_RETRY_INTERVAL_US) {
            bool replay = false;
            bool waiting_give_up = false;
            taskENTER_CRITICAL(&s_profile_mux);
            if (s_request_offer_retries < LINK_FLOW_MAX_ATTEMPTS &&
                !link_recovery_budget_exhausted(s_recovery_started_us, now_us)) {
                ++s_request_offer_retries;
                ++s_request_retries;
                s_request_flow.state = LINK_FLOW_PENDING;
                s_request_flow.resend_requested = true;
                replay = true;
            } else {
                s_request_flow.state = LINK_FLOW_FAILED;
                waiting_give_up = true;
            }
            s_profile_request_waiting_offer = false;
            s_profile_request_offer_seen = false;
            taskEXIT_CRITICAL(&s_profile_mux);
            if (replay) {
                ESP_LOGW(TAG, "申请已受理但未收到提议，重放同一申请：flow=%" PRIu32
                         " retry=%u", s_request_flow.id,
                         (unsigned)s_request_offer_retries);
                log_recovery("request_replay", NULL);
                notify_tx_task();
            } else if (waiting_give_up) {
                dual_status_led_set_flow_error(true);
                ESP_LOGE(TAG, "Profile申请已受理但始终未收到鼠标侧的配置提议");
                log_recovery("request_no_offer", "retry_exhausted");
            }
        }

        /* ---------- M 侧：Profile 克隆提议（同一 flow 有界重发） ---------- */
        bool send_offer = false;
        bool offer_give_up = false;
        bool offer_was_retry = false;
        uint32_t offer_flow_id = 0;
        uint32_t offer_transfer_id = 0;
        uint32_t offer_crc32 = 0;
        taskENTER_CRITICAL(&s_profile_mux);
        if (s_role == DUAL_ROLE_MOUSE_HOST && peer_ready_for_flow &&
            dual_disconnect_barrier_allows_profile_offer(
                device_gone_barrier_pending(), device_gone_barrier_failed())) {
            const link_flow_action_t action = link_flow_poll(&s_offer_flow, now_us);
            if (action == LINK_FLOW_ACTION_SEND || action == LINK_FLOW_ACTION_RESEND) {
                offer_was_retry = action == LINK_FLOW_ACTION_RESEND;
                offer_flow_id = s_offer_flow.id;
                offer_transfer_id = s_profile_transfer_id;
                offer_crc32 = s_profile_crc32;
                s_offer_flow.peer_generation = s_peer_generation;
                link_flow_mark_sent(&s_offer_flow, now_us);
                if (offer_was_retry) {
                    ++s_offer_retries;
                }
                send_offer = true;
            } else if (action == LINK_FLOW_ACTION_GIVE_UP) {
                s_offer_flow.state = LINK_FLOW_FAILED;
                s_profile_pending = false;
                s_profile_phase = LINK_PROFILE_PHASE_IDLE;
                offer_give_up = true;
            }
        }
        taskEXIT_CRITICAL(&s_profile_mux);
        if (send_offer) {
            uint8_t offer[DUAL_LINK_PROFILE_OFFER_LENGTH];
            write_u32_le(&offer[0], offer_flow_id);
            write_u32_le(&offer[4], offer_transfer_id);
            write_u32_le(&offer[8], offer_crc32);
            if (send_status_frame(DUAL_MESSAGE_PROFILE_OFFER,
                                  offer, sizeof(offer))) {
                ESP_LOGI(TAG, "发送Profile克隆提议：flow=%" PRIu32 " attempt=%u",
                         offer_flow_id, (unsigned)s_offer_flow.attempts);
                log_recovery(offer_was_retry ? "offer_resend" : "offer_sent", NULL);
            } else {
                taskENTER_CRITICAL(&s_profile_mux);
                if (s_offer_flow.id == offer_flow_id) {
                    s_offer_flow.state = LINK_FLOW_FAILED;
                }
                taskEXIT_CRITICAL(&s_profile_mux);
                dual_status_led_set_flow_error(true);
                ESP_LOGE(TAG, "Profile克隆提议无法发出：flow=%" PRIu32, offer_flow_id);
            }
        }
        if (offer_give_up) {
            dual_status_led_set_flow_error(true);
            ESP_LOGE(TAG, "Profile克隆提议在预算内未获确认：flow=%" PRIu32,
                     s_offer_flow.id);
            log_recovery("offer_give_up", NULL);
        }

        /* ---------- M 侧：COMMIT 确认与最终挂载结果（等价重放） ---------- */
        link_flow_action_t commit_action = LINK_FLOW_ACTION_NONE;
        taskENTER_CRITICAL(&s_profile_mux);
        if (link_commit_poll_enabled(s_profile_waiting_host)) {
            commit_action = link_flow_poll(&s_commit_flow, now_us);
        }
        taskEXIT_CRITICAL(&s_profile_mux);
        if (commit_action == LINK_FLOW_ACTION_RESEND) {
            if (send_profile_commit_frame()) {
                ++s_commit_replays;
                ESP_LOGW(TAG, "Profile确认缺失，重放同一transfer的COMMIT：transfer=%" PRIu32
                         " attempt=%u", s_profile_transfer_id,
                         (unsigned)s_commit_flow.attempts);
                log_recovery("commit_replay", NULL);
            }
        } else if (commit_action == LINK_FLOW_ACTION_GIVE_UP) {
            if (s_profile_retransmit_attempts < LINK_PROFILE_RETRANSMIT_MAX) {
                ++s_profile_retransmit_attempts;
                ++s_profile_restarts;
                taskENTER_CRITICAL(&s_profile_mux);
                s_commit_flow.state = LINK_FLOW_IDLE;
                s_profile_commit_receipt_seen = false;
                if (s_role == DUAL_ROLE_MOUSE_HOST && s_peer_online) {
                    s_profile_pending = true;
                    s_profile_phase = LINK_PROFILE_PHASE_BEGIN;
                    s_profile_offset = 0;
                    s_profile_peer_generation_valid = false;
                }
                taskEXIT_CRITICAL(&s_profile_mux);
                /* 不重置恢复计时：重传属于同一轮恢复，必须共用剩余预算。 */
                dual_status_led_set_flow_error(true);
                ESP_LOGW(TAG, "Profile未获最终确认，按同一transfer整份重传：transfer=%" PRIu32
                         " retransmit=%u", s_profile_transfer_id,
                         (unsigned)s_profile_retransmit_attempts);
                log_recovery("profile_retransmit", NULL);
                notify_tx_task();
            } else {
                taskENTER_CRITICAL(&s_profile_mux);
                s_commit_flow.state = LINK_FLOW_FAILED;
                s_profile_pending = false;
                s_profile_phase = LINK_PROFILE_PHASE_IDLE;
                taskEXIT_CRITICAL(&s_profile_mux);
                ++s_profile_failures;
                dual_status_led_set_flow_error(true);
                ESP_LOGE(TAG, "Profile最终确认预算耗尽，终止本轮克隆：transfer=%" PRIu32,
                         s_profile_transfer_id);
                log_recovery("profile_give_up", "retry_exhausted");
            }
        }

        bool host_probe_due = false;
        taskENTER_CRITICAL(&s_profile_mux);
        if (link_profile_host_probe_due(
                s_profile_waiting_host, s_profile_wait_host_last_probe_us, now_us)) {
            s_profile_wait_host_last_probe_us = now_us;
            host_probe_due = true;
        }
        taskEXIT_CRITICAL(&s_profile_mux);
        if (host_probe_due) {
            if (send_profile_commit_probe()) {
                ++s_commit_replays;
                ESP_LOGI(TAG, "等待主机期间发送同事务状态探测：transfer=%" PRIu32,
                         s_profile_transfer_id);
            } else {
                ESP_LOGW(TAG, "等待主机期间的状态探测暂未发送：transfer=%" PRIu32,
                         s_profile_transfer_id);
            }
        }

        unsigned processed = 0;
        tx_item_t item;

        unsigned motion_processed = 0;
        while (processed < DUAL_PROXY_LINK_TX_BATCH_LIMIT &&
               xQueueReceive(s_safety_tx_queue, &item, 0) == pdTRUE) {
            (void)send_tx_item(&item);
            ++processed;
        }

        /* 移动独占队列：先于软件输入，每批至少给两者各一个机会。
         * 移动条数计入 s_profile_motion_since_send，供 Profile 分片的公平性判据使用。 */
        if (processed < DUAL_PROXY_LINK_TX_BATCH_LIMIT &&
            xQueueReceive(s_motion_tx_queue, &item, 0) == pdTRUE) {
            (void)send_tx_item(&item);
            ++motion_processed;
            ++processed;
        }
        if (processed < DUAL_PROXY_LINK_TX_BATCH_LIMIT &&
            xQueueReceive(s_software_tx_queue, &item, 0) == pdTRUE) {
            (void)send_tx_item(&item);
            ++processed;
        }

        /* 心跳/链路状态（s_tx_queue）：低频，放在移动与厂商之后，通常队列为空不占配额。 */
        if (processed < DUAL_PROXY_LINK_TX_BATCH_LIMIT &&
            xQueueReceive(s_tx_queue, &item, 0) == pdTRUE) {
            (void)send_tx_item(&item);
            ++processed;
        }

        /* Reserve a bounded slot for vendor/control traffic.  It has its own
         * queue, so a vendor burst can neither block nor evict motion, while
         * the turn counter prevents a continuously full motion queue from
         * starving HID++ transactions. */
        if ((vendor_turn++ & 0x03U) == 0U && processed < DUAL_PROXY_LINK_TX_BATCH_LIMIT &&
            xQueueReceive(s_vendor_tx_queue, &item, 0) == pdTRUE) {
            (void)send_tx_item(&item);
            ++processed;
        }

        if (last_status_us == 0 || now_us - last_status_us >= LINK_PERIOD_MS * 1000LL) {
            send_link_status();
            last_status_us = now_us;
        }

        while (processed < DUAL_PROXY_LINK_TX_BATCH_LIMIT &&
               xQueueReceive(s_motion_tx_queue, &item, 0) == pdTRUE) {
            (void)send_tx_item(&item);
            ++motion_processed;
            ++processed;
            if (processed < DUAL_PROXY_LINK_TX_BATCH_LIMIT &&
                xQueueReceive(s_software_tx_queue, &item, 0) == pdTRUE) {
                (void)send_tx_item(&item);
                ++processed;
            }
        }

        while (processed < DUAL_PROXY_LINK_TX_BATCH_LIMIT &&
               xQueueReceive(s_software_tx_queue, &item, 0) == pdTRUE) {
            (void)send_tx_item(&item);
            ++processed;
        }

        if (processed < DUAL_PROXY_LINK_TX_BATCH_LIMIT &&
            xQueueReceive(s_vendor_tx_queue, &item, 0) == pdTRUE) {
            (void)send_tx_item(&item);
            ++processed;
        }

        if (motion_processed > 0) {
            const unsigned total = s_profile_motion_since_send + motion_processed;
            s_profile_motion_since_send = (uint8_t)(total > UINT8_MAX ? UINT8_MAX : total);
        }
        const bool safety_pending = s_safety_tx_queue != NULL &&
            uxQueueMessagesWaiting(s_safety_tx_queue) > 0;
        const bool motion_pending = s_motion_tx_queue != NULL &&
            (uxQueueMessagesWaiting(s_motion_tx_queue) > 0 ||
             uxQueueMessagesWaiting(s_software_tx_queue) > 0);
        if (hid_profile_stream_can_send(
                s_peer_online, safety_pending, motion_pending,
                s_profile_motion_since_send, LINK_PROFILE_FAIRNESS_LIMIT)) {
            if (profile_stream_send_one()) {
                s_profile_motion_since_send = 0;
            }
        }

        if (s_peer_online && now_us - s_last_peer_rx_us > LINK_TIMEOUT_MS * 1000LL) {
            s_peer_online = false;
            s_peer_role = DUAL_ROLE_UNRESOLVED;
            s_role_ack_logged = false;
            s_peer_sequence_initialized = false;
            /* 对端刚重启：清掉可能残留的半帧，并抓取接下来 96 个字节用于定位。 */
            uart_flush_input(LINK_UART);
            s_raw_dump_budget = 96U;
            taskENTER_CRITICAL(&s_profile_mux);
            /* 对端离线：所有在途事务停发但不丢身份，等新 HELLO 重新计时。 */
            if (link_flow_queued(&s_request_flow) || link_flow_pending(&s_request_flow)) {
                s_request_flow.resend_requested = false;
            }
            s_profile_request_waiting_offer = false;
            if (link_flow_pending(&s_offer_flow)) {
                s_offer_flow.resend_requested = false;
            }
            if (link_flow_pending(&s_commit_flow)) {
                s_commit_flow.resend_requested = false;
            }
            if (link_flow_pending(&s_gone_flow)) {
                s_gone_flow.resend_requested = false;
            }
            taskEXIT_CRITICAL(&s_profile_mux);
            dual_status_led_set_peer_connected(false);
            dual_status_led_set_peer_usb_ready(false);
            if (s_role == DUAL_ROLE_MOUSE_HOST) {
                dual_status_led_set_host_profile_ready(false);
            }
            ESP_LOGW(TAG, "UART1对端超时，清理实体输入");
            log_recovery("peer_timeout", NULL);
            queue_fault();
        }

        update_tx_queue_metrics();
        if (last_summary_us == 0 || now_us - last_summary_us >= 1000000LL) {
            const uint32_t tx_physical_hz = s_tx_physical_count - last_tx_physical;
            const uint32_t rx_physical_hz = s_rx_physical_count - last_rx_physical;
            const uint32_t tx_software_hz = s_tx_software_count - last_tx_software;
            const uint32_t rx_software_hz = s_rx_software_count - last_rx_software;
            /* 对端静默时长用来说明“收不到帧”是真丢包还是对端本来就安静。 */
            if (s_last_peer_rx_us == 0 || now_us <= s_last_peer_rx_us) {
                s_peer_silence_ms = 0U;
            } else {
                s_peer_silence_ms = (uint32_t)((now_us - s_last_peer_rx_us) / 1000);
            }
            size_t rx_pending = 0U;
            if (uart_get_buffered_data_len(LINK_UART, &rx_pending) == ESP_OK) {
                if ((uint32_t)rx_pending > s_rx_pending_peak) {
                    s_rx_pending_peak = (uint32_t)rx_pending;
                }
            }
            if (DUAL_PROXY_ENABLE_PERIODIC_STATS_LOG) {
            ESP_LOGI(TAG, "UART1统计 tx=%" PRIu32 " rx=%" PRIu32
                     " rx_bytes=%" PRIu32 " frame_err=%" PRIu32
                     " peer_silence_ms=%" PRIu32
                     " phys_tx/rx_hz=%" PRIu32 "/%" PRIu32
                     " soft_tx/rx_hz=%" PRIu32 "/%" PRIu32
                     " reject=%" PRIu32 " self=%" PRIu32 " rx_ovf=%" PRIu32
                     " rx_pend_peak=%" PRIu32 " hb_gap_peak_ms=%" PRIu32 " raw_lat_peak_us=%" PRId64 " q=%" PRIu32 " peak=%" PRIu32
                     " overflow=%" PRIu32 " drop=%" PRIu32 " write_fail=%" PRIu32
                     " vendor_overflow=%" PRIu32 " vendor_drop=%" PRIu32
                     " motion_overflow=%" PRIu32 " motion_drop=%" PRIu32
                     " peer=%s profile=%" PRIu32 "/%" PRIu32 "/%" PRIu32
                     " restart=%" PRIu32 " fail=%" PRIu32
                     " conn=%" PRIu32 " gone_retry=%" PRIu32 " gone_fail=%" PRIu32
                     " req_retry=%" PRIu32 " offer_retry=%" PRIu32
                     " commit_replay=%" PRIu32 " budget_exhausted=%" PRIu32,
                     s_tx_count, s_rx_count,
                     s_rx_bytes, s_crc_or_frame_errors, s_peer_silence_ms,
                     tx_physical_hz, rx_physical_hz,
                     tx_software_hz, rx_software_hz,
                     s_rejected_peers, s_self_frames, s_rx_overflows,
                     s_rx_pending_peak, s_heartbeat_gap_peak_ms, s_raw_tx_latency_peak_us, s_tx_queue_current,
                      s_tx_queue_peak, s_tx_queue_overflows, s_tx_queue_drops,
                      s_tx_write_failures, s_vendor_queue_overflows, s_vendor_queue_drops,
                      s_motion_queue_overflows, s_motion_queue_drops,
                      s_peer_online ? "online" : "offline",
                      s_profile_starts, s_profile_chunks, s_profile_commits,
                      s_profile_restarts, s_profile_failures,
                      s_mouse_connection_id, s_gone_retries, s_gone_failures,
                      s_request_retries, s_offer_retries, s_commit_replays,
                      s_budget_exhausted);
            /*
             * 帧级收发统计：板间每帧都带全局序号，两板打同一行，
             * 工具据此做流入/流出对照（M.tx_move ↔ P.rx_move 等）。
             */
            const uint32_t tx_move = s_tx_type_count[DUAL_MESSAGE_RAW_HID_INPUT] +
                s_tx_type_count[DUAL_MESSAGE_PHYSICAL_MOUSE];
            const uint32_t rx_move = s_rx_type_count[DUAL_MESSAGE_RAW_HID_INPUT] +
                s_rx_type_count[DUAL_MESSAGE_PHYSICAL_MOUSE];
            const uint32_t tx_ctrl = s_tx_type_count[DUAL_MESSAGE_HID_SET_REPORT] +
                s_tx_type_count[DUAL_MESSAGE_HID_GET_REPORT_REQUEST] +
                s_tx_type_count[DUAL_MESSAGE_HID_GET_REPORT_RESPONSE] +
                s_tx_type_count[DUAL_MESSAGE_VENDOR_CONTROL_REQUEST] +
                s_tx_type_count[DUAL_MESSAGE_VENDOR_CONTROL_RESPONSE];
            const uint32_t rx_ctrl = s_rx_type_count[DUAL_MESSAGE_HID_SET_REPORT] +
                s_rx_type_count[DUAL_MESSAGE_HID_GET_REPORT_REQUEST] +
                s_rx_type_count[DUAL_MESSAGE_HID_GET_REPORT_RESPONSE] +
                s_rx_type_count[DUAL_MESSAGE_VENDOR_CONTROL_REQUEST] +
                s_rx_type_count[DUAL_MESSAGE_VENDOR_CONTROL_RESPONSE];
            const uint32_t tx_ack = s_tx_type_count[DUAL_MESSAGE_FLOW_ACK] +
                s_tx_type_count[DUAL_MESSAGE_PROFILE_ACK] +
                s_tx_type_count[DUAL_MESSAGE_ROLE_ACK];
            const uint32_t rx_ack = s_rx_type_count[DUAL_MESSAGE_FLOW_ACK] +
                s_rx_type_count[DUAL_MESSAGE_PROFILE_ACK] +
                s_rx_type_count[DUAL_MESSAGE_ROLE_ACK];
            const uint32_t tx_beat = s_tx_type_count[DUAL_MESSAGE_LINK_HELLO] +
                s_tx_type_count[DUAL_MESSAGE_LINK_PING];
            const uint32_t rx_beat = s_rx_type_count[DUAL_MESSAGE_LINK_HELLO] +
                s_rx_type_count[DUAL_MESSAGE_LINK_PING];
            const uint32_t tx_prof = s_tx_type_count[DUAL_MESSAGE_PROFILE_REQUEST] +
                s_tx_type_count[DUAL_MESSAGE_PROFILE_OFFER] +
                s_tx_type_count[DUAL_MESSAGE_PROFILE_BEGIN] +
                s_tx_type_count[DUAL_MESSAGE_PROFILE_CHUNK] +
                s_tx_type_count[DUAL_MESSAGE_PROFILE_COMMIT];
            const uint32_t rx_prof = s_rx_type_count[DUAL_MESSAGE_PROFILE_REQUEST] +
                s_rx_type_count[DUAL_MESSAGE_PROFILE_OFFER] +
                s_rx_type_count[DUAL_MESSAGE_PROFILE_BEGIN] +
                s_rx_type_count[DUAL_MESSAGE_PROFILE_CHUNK] +
                s_rx_type_count[DUAL_MESSAGE_PROFILE_COMMIT];
            const uint32_t tx_soft = s_tx_type_count[DUAL_MESSAGE_SOFTWARE_MOUSE] +
                s_tx_type_count[DUAL_MESSAGE_SOFTWARE_RELEASE] +
                s_tx_type_count[DUAL_MESSAGE_PHYSICAL_RELEASE] +
                s_tx_type_count[DUAL_MESSAGE_DEVICE_GONE];
            const uint32_t rx_soft = s_rx_type_count[DUAL_MESSAGE_SOFTWARE_MOUSE] +
                s_rx_type_count[DUAL_MESSAGE_SOFTWARE_RELEASE] +
                s_rx_type_count[DUAL_MESSAGE_PHYSICAL_RELEASE] +
                s_rx_type_count[DUAL_MESSAGE_DEVICE_GONE];
            ESP_LOGI(TAG, "UART1帧统计 tx_move=%" PRIu32 " rx_move=%" PRIu32
                     " tx_ctrl=%" PRIu32 " rx_ctrl=%" PRIu32
                     " tx_ack=%" PRIu32 " rx_ack=%" PRIu32
                     " tx_beat=%" PRIu32 " rx_beat=%" PRIu32
                     " tx_prof=%" PRIu32 " rx_prof=%" PRIu32
                     " tx_soft=%" PRIu32 " rx_soft=%" PRIu32
                     " seq_gap=%" PRIu32 " seq_evt=%" PRIu32
                     " seq_max=%" PRIu32 " seq_back=%" PRIu32,
                     tx_move, rx_move, tx_ctrl, rx_ctrl, tx_ack, rx_ack,
                     tx_beat, rx_beat, tx_prof, rx_prof, tx_soft, rx_soft,
                     s_peer_seq_gap, s_peer_seq_gap_events,
                     s_peer_seq_gap_max, s_peer_seq_back);
            log_queue_metrics("uart1_tx", &s_tx_queue_metrics);
            log_queue_metrics("uart1_motion", &s_motion_tx_queue_metrics);
            log_queue_metrics("uart1_safety", &s_safety_tx_queue_metrics);
            log_queue_metrics("uart1_software", &s_software_tx_queue_metrics);
            log_queue_metrics("uart1_vendor", &s_vendor_tx_queue_metrics);
            log_uart_event_window_metrics();
            }
            last_tx_physical = s_tx_physical_count;
            last_rx_physical = s_rx_physical_count;
            last_tx_software = s_tx_software_count;
            last_rx_software = s_rx_software_count;
            last_summary_us = now_us;
        }

        /* A continuously populated queue gets a 1 ms budget break at 1 kHz. */
        if (tx_queues_have_items() || profile_pending) {
            vTaskDelay(1);
            /* Do not re-enter the 250 ms heartbeat wait while backlog remains. */
            continue;
        }
    }
}

static void link_rx_task(void *argument)
{
    (void)argument;
    dual_parser_t parser;
    dual_parser_init(&parser, on_link_frame, NULL);
    uart_event_t event;
    int64_t last_dequeue_us = 0;
    while (true) {
        if (role_probe_checkpoint(false)) {
            dual_parser_init(&parser, on_link_frame, NULL);
            last_dequeue_us = 0;
            continue;
        }
        if (xQueueReceive(s_uart_event_queue, &event, pdMS_TO_TICKS(20)) != pdTRUE) {
            continue;
        }
        const int64_t dequeued_us = esp_timer_get_time();
        const bool has_interval = last_dequeue_us > 0 &&
            dequeued_us >= last_dequeue_us;
        const uint64_t interval_us = has_interval ?
            (uint64_t)(dequeued_us - last_dequeue_us) : 0U;
        last_dequeue_us = dequeued_us;
        const uint32_t waiting_depth =
            (uint32_t)uxQueueMessagesWaiting(s_uart_event_queue);
        const uart_event_metric_type_t metric_type = uart_event_metric_type(event.type);
        uart_event_note_depth(waiting_depth);
        queue_metric_increment(&s_uart_event_consumed);
        if (event.type == UART_BREAK) {
            /* BREAK 只在本板计数；收到后短暂屏蔽其源中断，避免持续入队。 */
            uart_break_note_and_suppress();
        }
        uint64_t parse_us = 0U;
        if (event.type == UART_DATA) {
            size_t remaining = event.size;
            while (remaining > 0) {
                uint8_t receive_buffer[LINK_RX_CHUNK_SIZE];
                const size_t requested = remaining < sizeof(receive_buffer) ?
                    remaining : sizeof(receive_buffer);
                const int received = uart_read_bytes(LINK_UART, receive_buffer, requested, 0);
                if (received <= 0) {
                    ++s_crc_or_frame_errors;
                    break;
                }
                s_rx_bytes += (uint32_t)received;
                if (s_raw_dump_budget > 0U) {
                    /* 只在对端刚被判离线时抓取少量字节，避免刷屏。 */
                    char hex[3 * LINK_RX_CHUNK_SIZE + 1];
                    size_t used = 0;
                    uint32_t remaining = s_raw_dump_budget;
                    for (int index = 0; index < received && remaining > 0U; ++index) {
                        const int written = snprintf(&hex[used], sizeof(hex) - used,
                                                     "%02X ", receive_buffer[index]);
                        if (written <= 0) {
                            break;
                        }
                        used += (size_t)written;
                        --remaining;
                    }
                    s_raw_dump_budget = remaining;
                    if (used > 0U) {
                        hex[used] = '\0';
                        ESP_LOGW(TAG, "UART1原始字节(%d)：%s", received, hex);
                    }
                }
                const int64_t parse_begin_us = esp_timer_get_time();
                dual_parser_feed(&parser, receive_buffer, (size_t)received);
                const int64_t parse_end_us = esp_timer_get_time();
                if (parse_end_us >= parse_begin_us) {
                    parse_us += (uint64_t)(parse_end_us - parse_begin_us);
                }
                remaining -= (size_t)received;
            }
        } else if (event.type == UART_FIFO_OVF || event.type == UART_BUFFER_FULL) {
            /*
             * 接收缓冲溢出只意味着“这一小段字节丢了”，绝不该把整条链路判成故障：
             * 之前这里调用 queue_fault()，上层随即撤掉接收端 USB——表现就是
             * “一动鼠标就断开”（实测现场：P 板 `UART1接收缓冲溢出，清理输入和
             * 实体状态` 紧跟 `TinyUSB Driver installed`，随后克隆消失）。
             * 现在只清缓冲、重同步解析器并计数，克隆保持在线。
             */
            ++s_rx_overflows;
            queue_metric_increment(&s_uart_event_overflow);
            if (event.type == UART_FIFO_OVF) {
                queue_metric_increment(&s_uart_fifo_overflow_events);
            } else {
                queue_metric_increment(&s_uart_buffer_full_events);
            }
            ESP_LOGW(TAG, "UART1接收缓冲溢出：丢弃并重同步（累计=%" PRIu32 "），不断开接收端",
                     s_rx_overflows);
            uart_flush_input(LINK_UART);
            queue_metric_add(&s_uart_event_reset_dropped,
                             (uint32_t)uxQueueMessagesWaiting(s_uart_event_queue));
            xQueueReset(s_uart_event_queue);
            dual_parser_init(&parser, on_link_frame, NULL);
        }

        const int64_t handled_us = esp_timer_get_time();
        const uint64_t handle_us = handled_us >= dequeued_us ?
            (uint64_t)(handled_us - dequeued_us) : 0U;
        uart_event_record_metrics(metric_type, waiting_depth, handle_us, has_interval,
                                  interval_us, event.type == UART_DATA, parse_us);

        /* BREAK 只记本板，不人为延迟排空；其他事件维持原来的 1 tick 让步。 */
        if (event.type != UART_BREAK &&
            uxQueueMessagesWaiting(s_uart_event_queue) > 0) {
            vTaskDelay(1);
        }
    }
}

esp_err_t dual_uart1_start(
    uint8_t role,
    const uint8_t node_id[6],
    dual_link_frame_callback_t frame_callback,
    dual_link_fault_callback_t fault_callback)
{
    if (role > DUAL_ROLE_MOUSE_HOST || node_id == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    s_role = role;
    s_peer_role = DUAL_ROLE_UNRESOLVED;
    s_usb_state = DUAL_USB_STATE_WAITING;
    dual_status_led_set_host_profile_ready(false);
    dual_status_led_set_local_usb_ready(false);
    dual_status_led_set_peer_connected(false);
    dual_status_led_set_peer_usb_ready(false);
    memcpy(s_node_id, node_id, sizeof(s_node_id));
    /* 每次启动必须产生新的会话标识。旧实现截取启动时间低 16 位，
     * 相同时序的物理复位会重复 generation，使对端把新会话的低序号
     * Profile 当成旧帧持续拒绝。32 位硬件随机数将碰撞概率降至可忽略。 */
    do {
        s_generation = esp_random();
    } while (s_generation == 0U);
    s_next_sequence = 0;
    s_peer_sequence_initialized = false;
    memset(s_tx_type_count, 0, sizeof(s_tx_type_count));
    memset(s_rx_type_count, 0, sizeof(s_rx_type_count));
    s_peer_seq_gap = 0;
    s_peer_seq_gap_events = 0;
    s_peer_seq_gap_max = 0;
    s_peer_seq_back = 0;
    s_peer_generation_initialized = false;
    s_peer_online = false;
    s_peer_usb_state = DUAL_USB_STATE_WAITING;
    dual_status_led_set_peer_usb_ready(false);
    s_role_ack_logged = false;
    s_last_peer_rx_us = 0;
    s_tx_count = 0;
    s_rx_count = 0;
    s_tx_physical_count = 0;
    s_rx_physical_count = 0;
    s_tx_software_count = 0;
    s_rx_software_count = 0;
    s_crc_or_frame_errors = 0;
    s_rx_bytes = 0;
    s_peer_silence_ms = 0;
    s_raw_dump_budget = 0;
    s_rejected_peers = 0;
    s_tx_queue_current = 0;
    s_tx_queue_peak = 0;
    s_tx_queue_overflows = 0;
    s_tx_queue_drops = 0;
    s_tx_write_failures = 0;
    s_motion_queue_overflows = 0;
    s_motion_queue_drops = 0;
    s_vendor_queue_overflows = 0;
    s_vendor_queue_drops = 0;
    memset(&s_tx_queue_metrics, 0, sizeof(s_tx_queue_metrics));
    memset(&s_motion_tx_queue_metrics, 0, sizeof(s_motion_tx_queue_metrics));
    memset(&s_safety_tx_queue_metrics, 0, sizeof(s_safety_tx_queue_metrics));
    memset(&s_software_tx_queue_metrics, 0, sizeof(s_software_tx_queue_metrics));
    memset(&s_vendor_tx_queue_metrics, 0, sizeof(s_vendor_tx_queue_metrics));
    s_uart_event_consumed = 0U;
    s_uart_event_overflow = 0U;
    s_uart_event_reset_dropped = 0U;
    s_uart_fifo_overflow_events = 0U;
    s_uart_buffer_full_events = 0U;
    s_uart_event_peak = 0U;
    s_uart_event_current = 0U;
    s_uart_event_waiting = 0U;
    memset(&s_uart_event_window_metrics, 0, sizeof(s_uart_event_window_metrics));
    taskENTER_CRITICAL(&s_uart_break_suppression_mux);
    s_uart_break_suppression_active = false;
    s_uart_break_seen = 0U;
    s_uart_break_suppression_windows = 0U;
    s_uart_break_rearms = 0U;
    s_uart_break_suppression_failures = 0U;
    taskEXIT_CRITICAL(&s_uart_break_suppression_mux);
    s_frame_callback = frame_callback;
    s_fault_callback = fault_callback;
    s_fault_in_progress = false;
    s_profile_active_buffer = 0;
    s_profile_length = 0;
    s_profile_crc32 = 0;
    s_profile_transfer_id = 0;
    s_profile_offset = 0;
    s_profile_phase = LINK_PROFILE_PHASE_IDLE;
    s_profile_pending = false;
    link_flow_reset(&s_request_flow);
    s_profile_request_cleanup_ready = false;
    s_profile_request_waiting_offer = false;
    s_profile_request_offer_seen = false;
    s_profile_request_accepted_us = 0;
    s_request_offer_retries = 0;
    s_next_flow_id = s_generation;
    link_flow_reset(&s_offer_flow);
    link_flow_reset(&s_commit_flow);
    s_profile_waiting_host = false;
    s_profile_wait_host_last_probe_us = 0;
    s_profile_commit_receipt_seen = false;
    s_profile_retransmit_attempts = 0;
    link_flow_reset(&s_gone_flow);
    s_gone_completed_valid = false;
    s_gone_completed_accepted = false;
    s_gone_completed_event_id = 0U;
    s_gone_completed_peer_generation = 0U;
    s_mouse_connection_id = 1U;
    s_recovery_started_us = 0;
    s_gone_retries = 0;
    s_gone_failures = 0;
    s_request_retries = 0;
    s_offer_retries = 0;
    s_commit_replays = 0;
    s_budget_exhausted = 0;
    s_device_gone_reason = 0;
    s_profile_last_commit_us = 0;
    s_profile_peer_generation_valid = false;
    s_profile_motion_since_send = 0;
    s_profile_starts = 0;
    s_profile_chunks = 0;
    s_profile_commits = 0;
    s_profile_restarts = 0;
    s_profile_failures = 0;
    s_profile_buffer_mutex = xSemaphoreCreateMutex();
    if (s_profile_buffer_mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }

    const uart_config_t config = {
        .baud_rate = LINK_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    esp_err_t result = uart_param_config(LINK_UART, &config);
    if (result != ESP_OK) {
        return result;
    }
    result = uart_set_pin(LINK_UART, LINK_TX_GPIO, LINK_RX_GPIO, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (result != ESP_OK) {
        return result;
    }
    result = uart_driver_install(LINK_UART, LINK_RX_BUFFER_SIZE, LINK_TX_BUFFER_SIZE,
                                 LINK_EVENT_QUEUE_LENGTH, &s_uart_event_queue, 0);
    if (result != ESP_OK) {
        return result;
    }
    result = uart_set_rx_full_threshold(LINK_UART, 96);
    if (result != ESP_OK) {
        uart_driver_delete(LINK_UART);
        s_uart_event_queue = NULL;
        return result;
    }
    if (s_uart_break_rearm_timer == NULL) {
        const esp_timer_create_args_t break_rearm_timer_args = {
            .callback = uart_break_rearm_timer_callback,
            .arg = NULL,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "uart1_break_rearm",
        };
        result = esp_timer_create(&break_rearm_timer_args,
                                  &s_uart_break_rearm_timer);
        if (result != ESP_OK) {
            uart_driver_delete(LINK_UART);
            s_uart_event_queue = NULL;
            return result;
        }
    }
    s_tx_queue = xQueueCreate(LINK_TX_QUEUE_LENGTH, sizeof(tx_item_t));
    s_motion_tx_queue = xQueueCreate(LINK_MOTION_QUEUE_LENGTH, sizeof(tx_item_t));
    s_safety_tx_queue = xQueueCreate(LINK_SAFETY_QUEUE_LENGTH, sizeof(tx_item_t));
    s_software_tx_queue = xQueueCreate(LINK_SOFTWARE_QUEUE_LENGTH, sizeof(tx_item_t));
    s_vendor_tx_queue = xQueueCreate(LINK_VENDOR_QUEUE_LENGTH, sizeof(tx_item_t));
    if (s_tx_queue == NULL || s_motion_tx_queue == NULL || s_safety_tx_queue == NULL ||
        s_software_tx_queue == NULL || s_vendor_tx_queue == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(link_rx_task, "dual_uart1_rx", 4096, NULL, LINK_TASK_PRIORITY, &s_rx_task) != pdPASS ||
        xTaskCreate(link_tx_task, "dual_uart1_tx", 4096, NULL, LINK_TASK_PRIORITY, &s_tx_task) != pdPASS) {
        if (s_rx_task != NULL) {
            vTaskDelete(s_rx_task);
            s_rx_task = NULL;
        }
        if (s_tx_task != NULL) {
            vTaskDelete(s_tx_task);
            s_tx_task = NULL;
        }
        vQueueDelete(s_tx_queue);
        vQueueDelete(s_motion_tx_queue);
        vQueueDelete(s_safety_tx_queue);
        vQueueDelete(s_software_tx_queue);
        vQueueDelete(s_vendor_tx_queue);
        s_tx_queue = NULL;
        s_motion_tx_queue = NULL;
        s_safety_tx_queue = NULL;
        s_software_tx_queue = NULL;
        s_vendor_tx_queue = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t dual_uart1_begin_role_probe(void)
{
    if (s_rx_task == NULL || s_tx_task == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    __atomic_store_n(&s_role_probe_requested, true, __ATOMIC_RELEASE);
    notify_tx_task();
    const int64_t deadline = esp_timer_get_time() + 3000000LL;
    while (!__atomic_load_n(&s_role_probe_rx_parked, __ATOMIC_ACQUIRE) ||
           !__atomic_load_n(&s_role_probe_tx_parked, __ATOMIC_ACQUIRE)) {
        if (esp_timer_get_time() >= deadline) {
            /* 保持暂停请求，禁止在未知所有权状态下重用旧会话。 */
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(1);
    }
    /* 生产者已停止且 TX 已交出所有权：最后释放帧后不再发送任何旧队列输入。
     * UART 只证明写入/排空，接收端是否收到仍需真实链路验收。 */
    if (s_role == DUAL_ROLE_MOUSE_HOST) {
        const uint8_t reason = 1U;
        if (!send_status_frame(DUAL_MESSAGE_PHYSICAL_RELEASE, &reason, 1U) ||
            !send_status_frame(DUAL_MESSAGE_SOFTWARE_RELEASE, NULL, 0U)) {
            return ESP_FAIL;
        }
    }
    if (uart_wait_tx_done(LINK_UART, pdMS_TO_TICKS(200)) != ESP_OK) {
        return ESP_ERR_TIMEOUT;
    }
    reset_tx_queues();
    (void)uart_flush_input(LINK_UART);
    xQueueReset(s_uart_event_queue);
    s_role = DUAL_ROLE_UNRESOLVED;
    s_peer_role = DUAL_ROLE_UNRESOLVED;
    s_usb_state = DUAL_USB_STATE_WAITING;
    s_peer_usb_state = DUAL_USB_STATE_WAITING;
    const uint32_t previous_generation = s_generation;
    do {
        s_generation = esp_random();
    } while (s_generation == 0U || s_generation == previous_generation);
    s_peer_online = false;
    s_peer_generation_initialized = false;
    s_peer_sequence_initialized = false;
    s_role_ack_logged = false;
    s_last_peer_rx_us = 0;
    s_next_sequence = 0;
    s_next_flow_id = s_generation;
    s_recovery_started_us = 0;
    s_gone_completed_valid = false;
    s_gone_completed_accepted = false;
    s_gone_completed_event_id = 0U;
    s_gone_completed_peer_generation = 0U;
    s_mouse_connection_id = 1U;
    s_profile_length = 0;
    s_profile_crc32 = 0;
    s_profile_transfer_id = 0;
    s_profile_offset = 0;
    s_profile_pending = false;
    s_profile_phase = LINK_PROFILE_PHASE_IDLE;
    s_profile_peer_generation_valid = false;
    s_profile_last_commit_us = 0;
    s_profile_waiting_host = false;
    s_profile_wait_host_last_probe_us = 0;
    s_profile_commit_receipt_seen = false;
    s_profile_retransmit_attempts = 0;
    s_profile_request_cleanup_ready = false;
    s_profile_request_waiting_offer = false;
    s_profile_request_waiting_device = false;
    s_profile_request_offer_seen = false;
    s_profile_request_accepted_us = 0;
    s_request_offer_retries = 0;
    link_flow_reset(&s_request_flow);
    link_flow_reset(&s_offer_flow);
    link_flow_reset(&s_commit_flow);
    link_flow_reset(&s_gone_flow);
    dual_status_led_set_peer_connected(false);
    dual_status_led_set_peer_usb_ready(false);
    dual_status_led_set_host_profile_ready(false);
    __atomic_store_n(&s_role_probe_requested, false, __ATOMIC_RELEASE);
    /* 返回前确认两个任务已离开旧暂停点，避免下一次暂停误用旧 ACK。 */
    while (__atomic_load_n(&s_role_probe_rx_parked, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&s_role_probe_tx_parked, __ATOMIC_ACQUIRE)) {
        vTaskDelay(1);
    }
    ESP_LOGI(TAG, "USB身份重新探测：已作废旧UART1会话 generation=%" PRIu32,
             s_generation);
    return ESP_OK;
}

esp_err_t dual_uart1_lock_role(uint8_t role)
{
    if (role != DUAL_ROLE_PC_DEVICE && role != DUAL_ROLE_MOUSE_HOST) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_role == role) {
        /* 重复锁定只同步 P 本地与 peer 状态，不从旧 s_usb_state 恢复 M 的
         * Profile ACK latch，也不清除已收到的当前 ACK。生命周期事件会作废旧 latch。 */
        dual_status_led_set_local_usb_ready(
            role == DUAL_ROLE_PC_DEVICE &&
            s_usb_state == DUAL_USB_STATE_HID_CONNECTED);
        dual_status_led_set_peer_connected(s_peer_online);
        dual_status_led_set_peer_usb_ready(
            s_peer_usb_state == DUAL_USB_STATE_HID_CONNECTED);
        return ESP_OK;
    }
    if (s_role != DUAL_ROLE_UNRESOLVED) {
        return ESP_ERR_INVALID_STATE;
    }
    s_role = role;
    /* M 不得从可能残留的 HID_CONNECTED 值恢复旧 Profile 就绪；只有匹配 ACK 可置位。
     * P 的本地 USB 状态可从当前状态同步，但其灯仍需完整 mounted 门控。 */
    dual_status_led_set_host_profile_ready(false);
    dual_status_led_set_local_usb_ready(
        role == DUAL_ROLE_PC_DEVICE &&
        s_usb_state == DUAL_USB_STATE_HID_CONNECTED);
    dual_status_led_set_peer_connected(s_peer_online);
    dual_status_led_set_peer_usb_ready(
        s_peer_usb_state == DUAL_USB_STATE_HID_CONNECTED);
    notify_tx_task();
    return ESP_OK;
}

void dual_uart1_set_usb_state(uint8_t usb_state)
{
    const bool connected = usb_state == DUAL_USB_STATE_HID_CONNECTED;
    if (s_role == DUAL_ROLE_MOUSE_HOST) {
        /* M 调用 HID_CONNECTED 的唯一运行时入口是匹配当前事务的成功 PROFILE_ACK。 */
        dual_status_led_set_host_profile_ready(connected);
        dual_status_led_set_local_usb_ready(false);
    } else if (s_role == DUAL_ROLE_PC_DEVICE) {
        dual_status_led_set_host_profile_ready(false);
        dual_status_led_set_local_usb_ready(connected);
    } else {
        dual_status_led_set_host_profile_ready(false);
        dual_status_led_set_local_usb_ready(false);
    }
    if (s_usb_state == usb_state) {
        return;
    }
    s_usb_state = usb_state;
    notify_tx_task();
}

bool dual_uart1_peer_online(void)
{
    return s_peer_online;
}

bool dual_uart1_peer_hid_ready(void)
{
    return s_peer_usb_state == DUAL_USB_STATE_HID_CONNECTED;
}

uint32_t dual_uart1_generation(void)
{
    return s_generation;
}

uint32_t dual_uart1_peer_generation(void)
{
    return s_peer_generation_initialized ? s_peer_generation : 0U;
}

void dual_uart1_set_profile_request_ready(bool ready)
{
    if (s_role != DUAL_ROLE_PC_DEVICE) {
        return;
    }
    s_profile_request_cleanup_ready = ready;
    taskENTER_CRITICAL(&s_profile_mux);
    if (!ready) {
        /* 已经发出的申请收不回来，但关门后不再重放，避免清理期间逃逸。 */
        if (link_flow_incomplete(&s_request_flow)) {
            s_request_flow.state = LINK_FLOW_FAILED;
            s_request_flow.resend_requested = false;
        }
        s_profile_request_waiting_offer = false;
    } else {
        /* 清理成功：开放新一代申请。 */
        link_flow_reset(&s_request_flow);
        s_profile_request_waiting_offer = false;
        s_profile_request_offer_seen = false;
        s_request_offer_retries = 0;
    }
    taskEXIT_CRITICAL(&s_profile_mux);
    if (ready) {
        notify_tx_task();
    }
}

esp_err_t dual_uart1_send_mouse(
    uint8_t interface_number,
    uint8_t report_id,
    uint8_t buttons,
    int16_t x,
    int16_t y,
    int8_t wheel,
    int8_t pan)
{
    uint8_t payload[9] = {
        interface_number,
        report_id,
        (uint8_t)(buttons & 0x1FU),
        (uint8_t)x,
        (uint8_t)((uint16_t)x >> 8),
        (uint8_t)y,
        (uint8_t)((uint16_t)y >> 8),
        (uint8_t)wheel,
        (uint8_t)pan,
    };
    return enqueue_item(DUAL_MESSAGE_PHYSICAL_MOUSE, payload, sizeof(payload));
}

esp_err_t dual_uart1_send_release(uint8_t reason)
{
    return enqueue_item(DUAL_MESSAGE_PHYSICAL_RELEASE, &reason, 1);
}

esp_err_t dual_uart1_send_software_mouse(const uint8_t *payload, size_t length)
{
    if (payload == NULL || (length != 7U && length != 8U) ||
        (length == 8U && !mouse_motion_smoother_valid_slot_count(payload[7]))) {
        return ESP_ERR_INVALID_ARG;
    }
    return enqueue_item(DUAL_MESSAGE_SOFTWARE_MOUSE, payload, (uint8_t)length);
}

esp_err_t dual_uart1_send_software_release(void)
{
    return enqueue_item(DUAL_MESSAGE_SOFTWARE_RELEASE, NULL, 0);
}

esp_err_t dual_uart1_send_device_gone(uint8_t reason)
{
    if (s_role != DUAL_ROLE_MOUSE_HOST) {
        return ESP_ERR_INVALID_STATE;
    }
    const int64_t now_us = esp_timer_get_time();
    taskENTER_CRITICAL(&s_profile_mux);
    if (link_gone_keeps_existing_event(device_gone_barrier_pending(),
                                       device_gone_barrier_failed(),
                                       s_gone_flow.id)) {
        /* 同一事件仍在途：沿用同一 event ID 与目标 generation，只请求重发。 */
        const uint32_t event_id = s_gone_flow.id;
        link_flow_request_resend(&s_gone_flow);
        taskEXIT_CRITICAL(&s_profile_mux);
        ++s_gone_retries;
        notify_tx_task();
        ESP_LOGW(TAG, "鼠标拔出屏障已在途，保持同一事件：event=%" PRIu32,
                 event_id);
        return ESP_OK;
    }
    const uint32_t event_id = next_flow_id();
    dual_uart1_cancel_vendor_hid_session();
    /* 新的物理拔出事件重新开始本轮恢复计时。 */
    recovery_note_trigger(now_us);
    s_gone_completed_valid = false;
    s_gone_completed_accepted = false;
    s_gone_completed_event_id = 0U;
    s_gone_completed_peer_generation = 0U;
    link_flow_start(&s_gone_flow, DUAL_MESSAGE_DEVICE_GONE, event_id, now_us,
                    LINK_GONE_EFFECTIVE_MAX_ATTEMPTS,
                    LINK_GONE_EFFECTIVE_RETRY_INTERVAL_US,
                    recovery_stage_timeout(now_us, LINK_GONE_STAGE_TIMEOUT_US));
    s_device_gone_reason = reason;
    /* Drop old bytes and in-flight retransmission state. A new Profile queued
     * after this point remains cached, but the TX task cannot OFFER it until
     * this event has been acknowledged by the same P generation. */
    link_flow_reset(&s_offer_flow);
    link_flow_reset(&s_commit_flow);
    s_profile_waiting_host = false;
    s_profile_wait_host_last_probe_us = 0;
    s_profile_commit_receipt_seen = false;
    s_profile_retransmit_attempts = 0;
    s_profile_pending = false;
    s_profile_length = 0;
    s_profile_offset = 0;
    s_profile_phase = LINK_PROFILE_PHASE_IDLE;
    s_profile_last_commit_us = 0;
    s_profile_peer_generation_valid = false;
    taskEXIT_CRITICAL(&s_profile_mux);
    notify_tx_task();
    ESP_LOGW(TAG, "建立鼠标拔出清理屏障：event=%" PRIu32 " reason=%u conn=%" PRIu32,
             event_id, reason, s_mouse_connection_id);
    log_recovery("gone_start", NULL);
    return ESP_OK;
}

esp_err_t dual_uart1_send_profile_ack_for_generation(
    uint32_t transfer_id,
    uint32_t crc32,
    uint8_t status,
    uint32_t expected_peer_generation)
{
    if (expected_peer_generation == 0U || !s_peer_generation_initialized ||
        expected_peer_generation != s_peer_generation ||
        transfer_id == 0U) {
        return ESP_ERR_INVALID_STATE;
    }
    /* 同时带上双方 generation：M 只会接受绑定自己当前会话与本端会话的确认。 */
    uint8_t payload[DUAL_LINK_PROFILE_ACK_LENGTH] = {0};
    write_u32_le(&payload[DUAL_LINK_PROFILE_ACK_TRANSFER_ID_OFFSET], transfer_id);
    write_u32_le(&payload[DUAL_LINK_PROFILE_ACK_CRC32_OFFSET], crc32);
    payload[DUAL_LINK_PROFILE_ACK_STATUS_OFFSET] = status;
    write_u32_le(&payload[DUAL_LINK_PROFILE_ACK_RECIPIENT_GENERATION_OFFSET],
                 expected_peer_generation);
    write_u32_le(&payload[DUAL_LINK_PROFILE_ACK_SENDER_GENERATION_OFFSET],
                 s_generation);
    const esp_err_t result = enqueue_item(
        DUAL_MESSAGE_PROFILE_ACK, payload, sizeof(payload));
    ESP_LOGI(TAG, "Profile确认排队：transfer=%" PRIu32 " crc=%08" PRIX32
             " status=%u target_generation=%" PRIu32 " sender_generation=%" PRIu32
             " result=%s",
             transfer_id, crc32, status, expected_peer_generation, s_generation,
             esp_err_to_name(result));
    return result;
}

esp_err_t dual_uart1_send_profile_ack(uint32_t transfer_id, uint32_t crc32, uint8_t status)
{
    return dual_uart1_send_profile_ack_for_generation(
        transfer_id, crc32, status, s_peer_generation);
}

esp_err_t dual_uart1_send_flow_ack(
    uint8_t acknowledged_type, uint32_t flow_id, uint8_t status)
{
    return dual_uart1_send_flow_ack_for_generation(
        acknowledged_type, flow_id, status, s_peer_generation);
}

esp_err_t dual_uart1_send_flow_ack_for_generation(
    uint8_t acknowledged_type,
    uint32_t flow_id,
    uint8_t status,
    uint32_t expected_peer_generation)
{
    if (acknowledged_type != DUAL_MESSAGE_PROFILE_REQUEST &&
        acknowledged_type != DUAL_MESSAGE_PROFILE_OFFER &&
        acknowledged_type != DUAL_MESSAGE_PROFILE_COMMIT &&
        acknowledged_type != DUAL_MESSAGE_DEVICE_GONE) {
        return ESP_ERR_INVALID_ARG;
    }
    if (expected_peer_generation == 0U || !s_peer_generation_initialized ||
        expected_peer_generation != s_peer_generation) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t payload[DUAL_LINK_FLOW_ACK_LENGTH] = {0};
    payload[DUAL_LINK_FLOW_ACK_TYPE_OFFSET] = acknowledged_type;
    write_u32_le(&payload[DUAL_LINK_FLOW_ACK_FLOW_ID_OFFSET], flow_id);
    payload[DUAL_LINK_FLOW_ACK_STATUS_OFFSET] = status;
    write_u32_le(
        &payload[DUAL_LINK_FLOW_ACK_RECIPIENT_GENERATION_OFFSET],
        expected_peer_generation);
    write_u32_le(
        &payload[DUAL_LINK_FLOW_ACK_SENDER_GENERATION_OFFSET], s_generation);
    const esp_err_t result = enqueue_item(DUAL_MESSAGE_FLOW_ACK, payload, sizeof(payload));
    ESP_LOGI(TAG, "确认帧排队：type=%02X flow=%" PRIu32
             " status=%u target_generation=%" PRIu32 " sender_generation=%" PRIu32
             " result=%s",
             acknowledged_type, flow_id, status, s_peer_generation, s_generation,
              esp_err_to_name(result));
    return result;
}

esp_err_t dual_uart1_send_raw_hid_input(
    uint8_t interface_number,
    uint8_t report_id,
    const uint8_t *data,
    size_t data_length)
{
    uint8_t payload[DUAL_PROXY_MAX_PAYLOAD] = {0};
    uint8_t payload_length = 0;
    if (!dual_hid_raw_input_encode(interface_number, report_id, data, data_length,
                                   payload, sizeof(payload), &payload_length)) {
        return ESP_ERR_INVALID_ARG;
    }
    return enqueue_item(DUAL_MESSAGE_RAW_HID_INPUT, payload, payload_length);
}

esp_err_t dual_uart1_send_hid_set_report(
    uint16_t transaction_id,
    uint8_t interface_number,
    uint8_t report_id,
    uint8_t report_type,
    const uint8_t *data,
    size_t data_length)
{
    uint8_t payload[DUAL_PROXY_MAX_PAYLOAD] = {0};
    uint8_t payload_length = 0;
    if (!dual_hid_set_report_encode(transaction_id, interface_number, report_id,
                                     report_type, data, data_length, payload,
                                     sizeof(payload), &payload_length)) {
        return ESP_ERR_INVALID_ARG;
    }
    return enqueue_item(DUAL_MESSAGE_HID_SET_REPORT, payload, payload_length);
}

esp_err_t dual_uart1_send_hid_get_request(
    uint16_t transaction_id,
    uint8_t interface_number,
    uint8_t report_id,
    uint8_t report_type,
    uint8_t requested_length)
{
    uint8_t payload[DUAL_PROXY_MAX_PAYLOAD] = {0};
    uint8_t payload_length = 0;
    if (!dual_hid_get_request_encode(transaction_id, interface_number, report_id,
                                      report_type, requested_length, payload,
                                      sizeof(payload), &payload_length)) {
        return ESP_ERR_INVALID_ARG;
    }
    return enqueue_item(DUAL_MESSAGE_HID_GET_REPORT_REQUEST, payload, payload_length);
}

esp_err_t dual_uart1_send_hid_get_response(
    uint16_t transaction_id,
    uint8_t status,
    uint8_t interface_number,
    uint8_t report_id,
    const uint8_t *data,
    size_t data_length)
{
    uint8_t payload[DUAL_PROXY_MAX_PAYLOAD] = {0};
    uint8_t payload_length = 0;
    if (!dual_hid_get_response_encode(transaction_id, status, interface_number,
                                      report_id, data, data_length, payload,
                                      sizeof(payload), &payload_length)) {
        return ESP_ERR_INVALID_ARG;
    }
    return enqueue_item(DUAL_MESSAGE_HID_GET_REPORT_RESPONSE, payload, payload_length);
}

esp_err_t dual_uart1_send_vendor_control_request(
    uint16_t transaction_id,
    uint8_t bm_request_type,
    uint8_t b_request,
    uint16_t w_value,
    uint16_t w_index,
    uint16_t w_length,
    const uint8_t *data,
    size_t data_length)
{
    uint8_t payload[DUAL_PROXY_MAX_PAYLOAD] = {0};
    uint8_t payload_length = 0;
    if (!dual_vendor_control_request_encode(transaction_id, bm_request_type,
                                            b_request, w_value, w_index, w_length,
                                            data, data_length, payload,
                                            sizeof(payload), &payload_length)) {
        return ESP_ERR_INVALID_ARG;
    }
    return enqueue_item(DUAL_MESSAGE_VENDOR_CONTROL_REQUEST, payload, payload_length);
}

esp_err_t dual_uart1_send_vendor_control_response(
    uint16_t transaction_id,
    uint8_t status,
    const uint8_t *data,
    size_t data_length)
{
    uint8_t payload[DUAL_PROXY_MAX_PAYLOAD] = {0};
    uint8_t payload_length = 0;
    if (!dual_vendor_control_response_encode(transaction_id, status, data,
                                             data_length, payload, sizeof(payload),
                                             &payload_length)) {
        return ESP_ERR_INVALID_ARG;
    }
    return enqueue_item(DUAL_MESSAGE_VENDOR_CONTROL_RESPONSE, payload, payload_length);
}

esp_err_t dual_uart1_send_vendor_session_begin(
    uint32_t p_generation,
    uint32_t m_generation,
    uint32_t epoch)
{
    if (s_role != DUAL_ROLE_PC_DEVICE || p_generation != s_generation ||
        m_generation == 0U || m_generation != dual_uart1_peer_generation()) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t payload[DUAL_LINK_VENDOR_SESSION_LENGTH];
    if (!dual_vendor_session_encode(p_generation, m_generation, epoch,
                                    payload, sizeof(payload))) {
        return ESP_ERR_INVALID_ARG;
    }
    return enqueue_item(DUAL_MESSAGE_VENDOR_SESSION_BEGIN, payload, sizeof(payload));
}

esp_err_t dual_uart1_send_vendor_session_ack(
    uint32_t p_generation,
    uint32_t m_generation,
    uint32_t epoch)
{
    if (s_role != DUAL_ROLE_MOUSE_HOST || m_generation != s_generation ||
        p_generation == 0U || p_generation != dual_uart1_peer_generation()) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t payload[DUAL_LINK_VENDOR_SESSION_LENGTH];
    if (!dual_vendor_session_encode(p_generation, m_generation, epoch,
                                    payload, sizeof(payload))) {
        return ESP_ERR_INVALID_ARG;
    }
    return enqueue_item(DUAL_MESSAGE_VENDOR_SESSION_ACK, payload, sizeof(payload));
}

esp_err_t dual_uart1_queue_profile(
    const uint8_t *blob,
    size_t length,
    uint32_t crc32)
{
    if (blob == NULL || length == 0 || length > HID_PROFILE_MAX_BLOB) {
        return ESP_ERR_INVALID_ARG;
    }
    /* 新传输要重新等与本次 transfer/generation 匹配的成功确认。 */
    dual_status_led_set_host_profile_ready(false);
    xSemaphoreTake(s_profile_buffer_mutex, portMAX_DELAY);
    uint8_t inactive_buffer;
    taskENTER_CRITICAL(&s_profile_mux);
    inactive_buffer = (uint8_t)(s_profile_active_buffer ^ 1U);
    taskEXIT_CRITICAL(&s_profile_mux);
    memcpy(s_profile_buffers[inactive_buffer], blob, length);
    taskENTER_CRITICAL(&s_profile_mux);
    s_profile_active_buffer = inactive_buffer;
    s_profile_length = (uint32_t)length;
    s_profile_crc32 = crc32;
    ++s_profile_transfer_id;
    if (s_profile_transfer_id == 0) {
        s_profile_transfer_id = 1;
    }
    s_profile_offset = 0;
    s_profile_phase = LINK_PROFILE_PHASE_BEGIN;
    s_profile_peer_generation_valid = false;
    s_profile_last_commit_us = 0;
    s_profile_motion_since_send = 0;
    s_profile_pending = false;
    link_flow_reset(&s_commit_flow);
    s_profile_waiting_host = false;
    s_profile_wait_host_last_probe_us = 0;
    s_profile_commit_receipt_seen = false;
    s_profile_retransmit_attempts = 0;
    /* 每采集到一份新 Profile 即进入新的物理鼠标连接周期。 */
    ++s_mouse_connection_id;
    if (s_mouse_connection_id == 0U) {
        s_mouse_connection_id = 1U;
    }
    const int64_t queue_us = esp_timer_get_time();
    /* 鼠标可能在 P 的请求后数小时才接入；新采集是新的恢复触发点。
     * 同一 transfer 的 COMMIT 重放不经过这里，因此不会无限延长预算。 */
    recovery_note_trigger(queue_us);
    link_flow_start(&s_offer_flow, DUAL_MESSAGE_PROFILE_OFFER, next_flow_id(),
                    queue_us, LINK_FLOW_MAX_ATTEMPTS, LINK_FLOW_RETRY_INTERVAL_US,
                    recovery_stage_timeout(queue_us, LINK_FLOW_ACK_TIMEOUT_US));
    taskEXIT_CRITICAL(&s_profile_mux);
    xSemaphoreGive(s_profile_buffer_mutex);
    notify_tx_task();
    ESP_LOGI(TAG, "Profile已缓存并排队克隆提议：conn=%" PRIu32 " transfer=%" PRIu32
             " len=%u", s_mouse_connection_id, s_profile_transfer_id,
             (unsigned)length);
    log_recovery("profile_queued", NULL);
    return ESP_OK;
}

void dual_uart1_cancel_profile(void)
{
    /* 拔出后不能在下一轮心跳或对端复位时重播旧鼠标描述符。 */
    dual_status_led_set_host_profile_ready(false);
    taskENTER_CRITICAL(&s_profile_mux);
    s_profile_pending = false;
    link_flow_reset(&s_offer_flow);
    link_flow_reset(&s_commit_flow);
    s_profile_waiting_host = false;
    s_profile_wait_host_last_probe_us = 0;
    s_profile_commit_receipt_seen = false;
    s_profile_retransmit_attempts = 0;
    s_profile_length = 0;
    s_profile_offset = 0;
    s_profile_phase = LINK_PROFILE_PHASE_IDLE;
    s_profile_last_commit_us = 0;
    s_profile_peer_generation_valid = false;
    taskEXIT_CRITICAL(&s_profile_mux);
}

void dual_uart1_deferred_refresh(void)
{
    /* P 的请求要求重新采集：旧提议与旧传输一律作废，由新采集重新排队。 */
    dual_status_led_set_host_profile_ready(false);
    taskENTER_CRITICAL(&s_profile_mux);
    s_profile_pending = false;
    link_flow_reset(&s_offer_flow);
    link_flow_reset(&s_commit_flow);
    s_profile_waiting_host = false;
    s_profile_wait_host_last_probe_us = 0;
    s_profile_commit_receipt_seen = false;
    s_profile_retransmit_attempts = 0;
    s_profile_phase = LINK_PROFILE_PHASE_IDLE;
    taskEXIT_CRITICAL(&s_profile_mux);
}

void dual_uart1_collect_stats(dual_stats_snapshot_t *snapshot)
{
    if (snapshot == NULL) {
        return;
    }
#define ADD_LINK_STAT(id, field) \
    dual_stats_snapshot_add_counter(snapshot, (uint8_t)(id), \
        (uint64_t)__atomic_load_n(&(field), __ATOMIC_RELAXED))
    ADD_LINK_STAT(DUAL_STAT_UART_TX, s_tx_count);
    ADD_LINK_STAT(DUAL_STAT_UART_RX, s_rx_count);
    ADD_LINK_STAT(DUAL_STAT_UART_RX_BYTES, s_rx_bytes);
    ADD_LINK_STAT(DUAL_STAT_UART_FRAME_ERR, s_crc_or_frame_errors);
    ADD_LINK_STAT(DUAL_STAT_UART_RX_OVERFLOW, s_rx_overflows);
    ADD_LINK_STAT(DUAL_STAT_UART_RX_PENDING_PEAK, s_rx_pending_peak);
    ADD_LINK_STAT(DUAL_STAT_UART_HEARTBEAT_GAP_PEAK_MS, s_heartbeat_gap_peak_ms);
    ADD_LINK_STAT(DUAL_STAT_UART_RAW_TX_LATENCY_PEAK_US, s_raw_tx_latency_peak_us);
    ADD_LINK_STAT(DUAL_STAT_UART_TX_WRITE_FAIL, s_tx_write_failures);
    ADD_LINK_STAT(DUAL_STAT_UART_VENDOR_DROPPED, s_vendor_queue_drops);
    ADD_LINK_STAT(DUAL_STAT_UART_MOTION_DROPPED, s_motion_queue_drops);
    ADD_LINK_STAT(DUAL_STAT_UART_PROFILE_FAIL, s_profile_failures);
    ADD_LINK_STAT(DUAL_STAT_UART_GONE_RETRY, s_gone_retries);
    ADD_LINK_STAT(DUAL_STAT_UART_GONE_FAIL, s_gone_failures);
    ADD_LINK_STAT(DUAL_STAT_UART_BUDGET_EXHAUSTED, s_budget_exhausted);
    ADD_LINK_STAT(DUAL_STAT_UART_FIFO_OVF_EVENTS, s_uart_fifo_overflow_events);
    ADD_LINK_STAT(DUAL_STAT_UART_BUFFER_FULL_EVENTS, s_uart_buffer_full_events);
    ADD_LINK_STAT(DUAL_STAT_UART_EVENT_RESET_DROPPED, s_uart_event_reset_dropped);
#undef ADD_LINK_STAT
    const QueueHandle_t queues[] = {
        s_tx_queue, s_motion_tx_queue, s_safety_tx_queue,
        s_software_tx_queue, s_vendor_tx_queue, s_uart_event_queue
    };
    const queue_metrics_t *metrics[] = {
        &s_tx_queue_metrics, &s_motion_tx_queue_metrics, &s_safety_tx_queue_metrics,
        &s_software_tx_queue_metrics, &s_vendor_tx_queue_metrics, NULL
    };
    const uint16_t capacities[] = {
        LINK_TX_QUEUE_LENGTH, LINK_MOTION_QUEUE_LENGTH, LINK_SAFETY_QUEUE_LENGTH,
        LINK_SOFTWARE_QUEUE_LENGTH, LINK_VENDOR_QUEUE_LENGTH, LINK_EVENT_QUEUE_LENGTH
    };
    const uint8_t ids[] = {
        DUAL_STATS_QUEUE_UART1_TX, DUAL_STATS_QUEUE_UART1_MOTION_TX,
        DUAL_STATS_QUEUE_UART1_SAFETY_TX, DUAL_STATS_QUEUE_UART1_SOFTWARE_TX,
        DUAL_STATS_QUEUE_UART1_VENDOR_TX, DUAL_STATS_QUEUE_UART1_EVENT
    };
    for (size_t index = 0; index < 5U; ++index) {
        const uint16_t depth = queues[index] == NULL ? DUAL_STATS_UNKNOWN_U16 :
            (uint16_t)uxQueueMessagesWaiting(queues[index]);
        const uint16_t peak = (uint16_t)__atomic_load_n(&metrics[index]->peak,
                                                        __ATOMIC_RELAXED);
        dual_stats_snapshot_add_queue(snapshot, ids[index], capacities[index], depth, peak,
            __atomic_load_n(&metrics[index]->received, __ATOMIC_RELAXED),
            __atomic_load_n(&metrics[index]->rejected, __ATOMIC_RELAXED),
            __atomic_load_n(&metrics[index]->dropped, __ATOMIC_RELAXED));
    }
    const uint16_t event_depth = s_uart_event_queue == NULL ? DUAL_STATS_UNKNOWN_U16 :
        (uint16_t)uxQueueMessagesWaiting(s_uart_event_queue);
    dual_stats_snapshot_add_queue(snapshot, DUAL_STATS_QUEUE_UART1_EVENT,
        LINK_EVENT_QUEUE_LENGTH, event_depth,
        (uint16_t)__atomic_load_n(&s_uart_event_peak, __ATOMIC_RELAXED),
        DUAL_STATS_UNKNOWN_U32, DUAL_STATS_UNKNOWN_U32,
        __atomic_load_n(&s_uart_event_reset_dropped, __ATOMIC_RELAXED));
    size_t rx_ring_depth_bytes = 0U;
    const uint16_t rx_ring_depth = uart_get_buffered_data_len(
        LINK_UART, &rx_ring_depth_bytes) == ESP_OK && rx_ring_depth_bytes <= UINT16_MAX
        ? (uint16_t)rx_ring_depth_bytes : DUAL_STATS_UNKNOWN_U16;
    dual_stats_snapshot_add_queue_unit(snapshot, DUAL_STATS_QUEUE_UART1_RX_RING_BYTES,
        DUAL_STATS_UNIT_BYTES, LINK_RX_BUFFER_SIZE, rx_ring_depth,
        (uint16_t)__atomic_load_n(&s_rx_pending_peak, __ATOMIC_RELAXED),
        DUAL_STATS_UNKNOWN_U32, DUAL_STATS_UNKNOWN_U32, DUAL_STATS_UNKNOWN_U32);
}

/*
 * 克隆是否已就绪（鼠标侧板判定）：只有收到绑定当前传输的成功 Profile ACK 之后
 * 才算完成。
 * 2026-09-27：按用户要求移除了"克隆完成前不转发纯移动"的抑制，本函数当前在
 * 固件内**没有调用者**，保留接口以便回退或将来复用（P 侧克隆未挂载时会按既有
 * 入口条件自行拒收并计数，不需要本侧提前拦截）。
 */
bool dual_uart1_clone_ready(void)
{
    return s_usb_state == DUAL_USB_STATE_HID_CONNECTED;
}

bool dual_uart1_clone_motion_merge_ready(void)
{
    const int64_t ack_us = __atomic_load_n(&s_clone_ack_us, __ATOMIC_ACQUIRE);
    return dual_uart1_clone_ready() && ack_us != 0 &&
        esp_timer_get_time() - ack_us >= DUAL_PROXY_CLONE_HANDSHAKE_GRACE_US &&
        !dual_uart1_profile_transfer_in_flight();
}

bool dual_uart1_profile_transfer_in_flight(void)
{
    bool in_flight = false;
    taskENTER_CRITICAL(&s_profile_mux);
    in_flight = s_profile_pending ||
        s_profile_phase != LINK_PROFILE_PHASE_IDLE ||
        link_flow_incomplete(&s_offer_flow) ||
        link_flow_incomplete(&s_commit_flow);
    taskEXIT_CRITICAL(&s_profile_mux);
    return in_flight;
}

bool dual_uart1_profile_waiting_host(void)
{
    bool waiting = false;
    taskENTER_CRITICAL(&s_profile_mux);
    waiting = s_profile_waiting_host && link_flow_pending(&s_commit_flow);
    taskEXIT_CRITICAL(&s_profile_mux);
    return waiting;
}
