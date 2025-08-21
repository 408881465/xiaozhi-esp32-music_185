#include "audio_player_unit.h"
#include "driver/uart.h"
#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include <string.h>
#include <stdio.h>

static const char* TAG = "AudioPlayerUnit";

// UART 句柄
static uart_port_t s_uart_num;

// 命令与应答缓存 (这些变量由UART事件任务写入，由调用任务读取)
// 注意：在多任务并发调用接口时，需要增加互斥锁保护这些共享变量。
// 当前设计假设一次只处理一个命令-响应周期。
static uint8_t s_command;
static uint8_t s_return_value[2];
static bool s_has_return_value;
static bool s_is_received; // 标志位，由事件任务设置，等待任务检查
static uint8_t s_received_data[32]; // 存储接收到的数据部分
static size_t s_received_data_len;
// static char s_raw_message[128]; // 用于调试打印原始帧，当前未使用

// 新增：UART 事件队列句柄
static QueueHandle_t s_uart_queue;
// 新增：用于通知响应已到达的信号量
static SemaphoreHandle_t s_response_semaphore;
// 新增：用于累积UART接收数据的缓冲区
#define UART_RX_BUFFER_SIZE 32 // 足够大的缓冲区来处理可能分段的帧
static uint8_t s_uart_rx_buffer[UART_RX_BUFFER_SIZE];
static size_t s_uart_rx_buffer_idx = 0;

// 静态函数声明
static void audio_player_unit_send_command(uint8_t command, uint8_t* data, size_t data_len, uint8_t* return_value);
static void audio_player_uart_event_task(void *pvParameters);
static void audio_player_process_received_data(uint8_t* data, size_t data_len);

/**
 * @brief 发送一条命令帧到串口
 */
static void audio_player_unit_send_command(uint8_t command, uint8_t* data, size_t data_len, uint8_t* return_value) {
    // 清空上次数据和状态
    memset(s_received_data, 0, sizeof(s_received_data));
    s_is_received = false; // 在发送新命令前重置接收标志

    // 构造帧 [CMD][~CMD][LEN]...[DATA]...[CHK]
    uint8_t message[32]; // 假设最大帧长32
    message[0] = command;
    message[1] = (~command) & 0xFF;
    message[2] = data_len;
    if (data_len && data) {
        memcpy(&message[3], data, data_len);
    }
    uint8_t sum = 0;
    for (size_t i = 0; i < 3 + data_len; i++) {
        sum += message[i];
    }
    message[3 + data_len] = sum & 0xFF;

    // 保存状态，供接收任务匹配
    s_command = command;
    if (return_value) {
        s_return_value[0] = return_value[0];
        s_return_value[1] = return_value[1];
        s_has_return_value = true;
    } else {
        s_has_return_value = false;
    }

    // 发送
    uart_write_bytes(s_uart_num, (const char*)message, 4 + data_len);

#ifdef CONFIG_LOG_DEFAULT_LEVEL_DEBUG
    // 打印调试信息
    {
        char dbg[128] = {0};
        size_t pos = 0;
        for (size_t i = 0; i < 4 + data_len && pos + 6 < sizeof(dbg); i++) {
            pos += snprintf(&dbg[pos], sizeof(dbg) - pos, "0x%02X ", message[i]);
        }
        ESP_LOGD(TAG, "<-- %s", dbg);
    }
#endif
}

/**
 * @brief 处理从UART接收到的数据，尝试解析帧
 * @param data 接收到的数据指针
 * @param data_len 接收到的数据长度
 */
static void audio_player_process_received_data2(uint8_t* data, size_t data_len) {
    // 将新接收到的数据追加到内部缓冲区
    if (s_uart_rx_buffer_idx + data_len > UART_RX_BUFFER_SIZE) {
        ESP_LOGW(TAG, "RX buffer overflow, discarding old data. idx: %d, len: %d", s_uart_rx_buffer_idx, data_len);
        // 简单处理：丢弃旧数据，清空缓冲区
        s_uart_rx_buffer_idx = 0;
    }
    memcpy(&s_uart_rx_buffer[s_uart_rx_buffer_idx], data, data_len);
    s_uart_rx_buffer_idx += data_len;

    // 循环尝试从缓冲区中解析完整帧
    // 最小帧长：CMD(1) + ~CMD(1) + LEN(1) + RV1(1) + RV2(1) + CHK(1) = 6 bytes
    while (s_uart_rx_buffer_idx >= 6) {
        uint8_t current_cmd_in_response = s_uart_rx_buffer[0];
        uint8_t current_cmd_inv_in_response = s_uart_rx_buffer[1];
        uint8_t payload_len_in_response = s_uart_rx_buffer[2]; // 这是实际数据部分的长度

        // 计算期望的完整帧长度
        // 帧格式: [CMD][~CMD][LEN][RV1][RV2][DATA...][CHK]
        // 总长度 = 3 (CMD,~CMD,LEN) + 2 (RV1,RV2) + payload_len + 1 (CHK) = 6 + payload_len
        size_t expected_frame_len = 6 + payload_len_in_response;

        if (s_uart_rx_buffer_idx < expected_frame_len) {
            // 缓冲区中数据不足以构成一个完整帧，等待更多数据
            break;
        }

        // 此时缓冲区中至少有一个完整的潜在帧
        uint8_t* frame_ptr = s_uart_rx_buffer; // 指向当前潜在帧的起始

        // 1. 帧头校验
        bool header_ok = false;
        // 假设响应帧的CMD和~CMD与发送的CMD匹配，或者对于特定命令(0x05)响应CMD是0x0A
        if ((current_cmd_in_response == 0x0A && s_command == 0x05) || // 特殊情况，例如播放器返回索引时
            (current_cmd_in_response == s_command && current_cmd_inv_in_response == ((~s_command) & 0xFF))) {
            header_ok = true;
        }

        // 2. 返回值校验 (如果期望返回值)
        bool valid_rv = true;
        if (s_has_return_value) {
            valid_rv = (frame_ptr[3] == s_return_value[0] && frame_ptr[4] == s_return_value[1]);
        }

        // 3. 校验和
        uint8_t calculated_checksum = 0;
        for (size_t i = 0; i < expected_frame_len - 1; i++) {
            calculated_checksum += frame_ptr[i];
        }
        bool checksum_ok = (frame_ptr[expected_frame_len - 1] == (calculated_checksum & 0xFF));

        if (header_ok && valid_rv && checksum_ok) {
            // 帧有效！
            s_received_data_len = payload_len_in_response;
            // 数据部分从帧的第5个字节开始 (索引4是RV2，索引5是数据开始)
            memcpy(s_received_data, &frame_ptr[5], s_received_data_len);
            s_is_received = true; // 设置接收成功标志

#ifdef CONFIG_LOG_DEFAULT_LEVEL_DEBUG
            // 打印接收到的帧
            {
                char dbg[128] = {0};
                size_t pos = 0;
                for (size_t i = 0; i < expected_frame_len && pos + 6 < sizeof(dbg); i++) {
                    pos += snprintf(&dbg[pos], sizeof(dbg) - pos, "0x%02X ", frame_ptr[i]);
                }
                ESP_LOGD(TAG, "--> %s", dbg); // 更改为 --> 表示接收
            }
#endif
            // 释放信号量，通知等待任务响应已到达
            if (s_response_semaphore != NULL) {
                xSemaphoreGive(s_response_semaphore);
            }

            // 从缓冲区中移除已处理的帧
            memmove(s_uart_rx_buffer, s_uart_rx_buffer + expected_frame_len, s_uart_rx_buffer_idx - expected_frame_len);
            s_uart_rx_buffer_idx -= expected_frame_len;
        } else {
            // 帧无效，丢弃第一个字节并尝试重新同步
            ESP_LOGW(TAG, "Invalid frame detected. Discarding first byte. Header: %d, RV: %d, CHK: %d. Frame: 0x%02X 0x%02X 0x%02X ...",
                     header_ok, valid_rv, checksum_ok, frame_ptr[0], frame_ptr[1], frame_ptr[2]);
            memmove(s_uart_rx_buffer, s_uart_rx_buffer + 1, s_uart_rx_buffer_idx - 1);
            s_uart_rx_buffer_idx -= 1;
        }
    }
}

static void audio_player_process_received_data(uint8_t* data, size_t data_len) {
    // 最小帧长
    if (data_len < 6) {
        ESP_LOGW(TAG, "Received data too short");
        return;
    }
    // 最大帧长
    if (data_len > UART_RX_BUFFER_SIZE) {
        ESP_LOGW(TAG, "Received data too long");
        return;
    }

    uint8_t current_cmd_in_response = data[0];
    uint8_t current_cmd_inv_in_response = data[1];
    uint8_t payload_len_in_response = data[2];
    size_t expected_frame_len = 6 + payload_len_in_response;

    if (data_len < expected_frame_len) {
        ESP_LOGW(TAG, "Received data not a complete frame");
        return;
    }

    // 校验
    bool header_ok = false;
    if ((current_cmd_in_response == 0x0A && s_command == 0x05) ||
        (current_cmd_in_response == s_command && current_cmd_inv_in_response == ((~s_command) & 0xFF))) {
        header_ok = true;
    }

    bool valid_rv = true;
    if (s_has_return_value) {
        valid_rv = (data[3] == s_return_value[0] && data[4] == s_return_value[1]);
    }

    uint8_t calculated_checksum = 0;
    for (size_t i = 0; i < expected_frame_len - 1; i++) {
        calculated_checksum += data[i];
    }
    bool checksum_ok = (data[expected_frame_len - 1] == (calculated_checksum & 0xFF));

    if (header_ok && valid_rv && checksum_ok) {
        s_received_data_len = payload_len_in_response;
        memcpy(s_received_data, &data[5], s_received_data_len);
        s_is_received = true;
        if (s_response_semaphore != NULL) {
            xSemaphoreGive(s_response_semaphore);
        }
    } else {
        ESP_LOGW(TAG, "Invalid frame received");
    }
}




/**
 * @brief UART 事件处理任务
 */
static void audio_player_uart_event_task(void *pvParameters) {
    uart_event_t event;
    uint8_t* dtmp = (uint8_t*) malloc(UART_RX_BUFFER_SIZE); // 临时缓冲区用于从UART读取数据

    if (!dtmp) {
        ESP_LOGE(TAG, "Failed to allocate UART RX buffer for event task");
        vTaskDelete(NULL);
    }

    while (1) {
        // 从 UART 事件队列中等待事件
        if (xQueueReceive(s_uart_queue, (void *)&event, (TickType_t)portMAX_DELAY)) {
            switch (event.type) {
                case UART_DATA: { // 使用大括号包裹，解决“jump to case label”错误
                    // 数据到达事件
                    ESP_LOGD(TAG, "[UART DATA]: %d bytes", event.size); // 避免频繁打印
                    int read_len = uart_read_bytes(s_uart_num, dtmp, event.size, 0); // 立即读取所有可用数据
                    if (read_len > 0) {
                        audio_player_process_received_data(dtmp, read_len);
                    }
                    break;
                }
                case UART_FIFO_OVF: { // 使用大括号包裹
                    ESP_LOGW(TAG, "hw fifo overflow");
                    uart_flush_input(s_uart_num); // 清空输入FIFO
                    xQueueReset(s_uart_queue); // 重置事件队列
                    s_uart_rx_buffer_idx = 0; // 清空内部接收缓冲区
                    break;
                }
                case UART_BUFFER_FULL: { // 使用大括号包裹
                    ESP_LOGW(TAG, "ring buffer full");
                    uart_flush_input(s_uart_num); // 清空输入环形缓冲区
                    xQueueReset(s_uart_queue); // 重置事件队列
                    s_uart_rx_buffer_idx = 0; // 清空内部接收缓冲区
                    break;
                }
                case UART_BREAK: { // 使用大括号包裹
                    ESP_LOGD(TAG, "uart rx break");
                    break;
                }
                case UART_PARITY_ERR: { // 使用大括号包裹
                    ESP_LOGE(TAG, "uart parity error");
                    break;
                }
                case UART_FRAME_ERR: { // 使用大括号包裹
                    ESP_LOGE(TAG, "uart frame error");
                    break;
                }
                // 添加缺失的枚举值，解决“enumeration value not handled”错误
                case UART_DATA_BREAK: {
                    ESP_LOGD(TAG, "uart data break event");
                    break;
                }
                case UART_PATTERN_DET: {
                    ESP_LOGD(TAG, "uart pattern detected event");
                    break;
                }
                case UART_WAKEUP: {
                    ESP_LOGD(TAG, "uart wakeup event");
                    break;
                }
                default: { // 使用大括号包裹
                    ESP_LOGD(TAG, "uart event type: %d", event.type);
                    break;
                }
            }
        }
    }
    free(dtmp);
    vTaskDelete(NULL);
}

bool audio_player_unit_begin(uart_port_t uart_num, int tx_io_num, int rx_io_num) {
    s_uart_num = uart_num;
    uart_config_t uart_config = {
        .baud_rate = UNIT_AUDIOPLAYER_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_APB,
    };

    // 配置 UART 参数
    if (uart_param_config(s_uart_num, &uart_config) != ESP_OK) {
        ESP_LOGE(TAG, "UART param config failed");
        return false;
    }

    // 设置 UART 引脚
    if (uart_set_pin(s_uart_num, tx_io_num, rx_io_num, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) != ESP_OK) {
        ESP_LOGE(TAG, "UART set pin failed");
        return false;
    }

    // 安装 UART 驱动，启用事件队列
    const int UART_RX_BUF_SIZE = 1024; // 接收缓冲区大小
    const int UART_TX_BUF_SIZE = 0;    // 发送缓冲区大小（直接发送，不需要）
    const int UART_EVENT_QUEUE_SIZE = 20; // UART 事件队列大小

    if (uart_driver_install(s_uart_num, UART_RX_BUF_SIZE, UART_TX_BUF_SIZE, UART_EVENT_QUEUE_SIZE, &s_uart_queue, 0) != ESP_OK) {
        ESP_LOGE(TAG, "UART driver install failed");
        return false;
    }

    // 创建响应信号量
    s_response_semaphore = xSemaphoreCreateBinary();
    if (s_response_semaphore == NULL) {
        ESP_LOGE(TAG, "Failed to create response semaphore");
        uart_driver_delete(s_uart_num);
        return false;
    }

    // 创建专用的 UART 事件处理任务
    // 任务栈大小根据实际需求调整，这里给4KB
    if (xTaskCreate(audio_player_uart_event_task, "audio_player_uart_task", 4096, NULL, 10, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create audio player UART task");
        vSemaphoreDelete(s_response_semaphore);
        uart_driver_delete(s_uart_num);
        return false;
    }

    uart_flush_input(s_uart_num); // 清空可能存在的残留数据

    // 可以在这里进行初始的SD卡检测，但如果该函数内部也调用了wait_for_response，
    // 建议将其移到 audio_player_unit_begin 返回 true 之后的主应用逻辑中。
    storage_device_t device = audio_player_unit_get_storage_device();
    if (device != AUDIO_PLAYER_STORAGE_DEVICE_SD) {
        ESP_LOGW(TAG, "SD card not detected or AudioPlayer not connected. Device: 0x%02X", device);
        return false; // 如果SD卡检测失败是致命错误，则返回false
    }
    audio_player_unit_set_volume(20);
    audio_player_unit_set_play_mode(AUDIO_PLAYER_MODE_ALL_LOOP);
    return true;
}

bool audio_player_unit_wait_for_response(uint32_t timeout_ms) {
    // 在等待前确保信号量是空的，避免处理旧的信号
    // xSemaphoreTake(s_response_semaphore, 0); // 尝试获取一次，确保是空的

    // 等待信号量被 UART 事件任务释放
    if (xSemaphoreTake(s_response_semaphore, pdMS_TO_TICKS(timeout_ms)) == pdTRUE) {
        // 信号量被成功获取，表示已收到有效响应
        return s_is_received; // 返回解析结果
    } else {
        // 超时或信号量未被释放
        ESP_LOGW(TAG, "Timed out waiting for response.");
        s_is_received = false; // 确保超时时标志为false
        return false;
    }
}

// 以下接口实现均对应原 Arduino 版逻辑，并使用新的 UART 事件驱动机制

play_status_t audio_player_unit_check_play_status(void) {
    uint8_t d[] = {0x00};
    uint8_t rv[] = {0x02, 0x00};
    audio_player_unit_send_command(0x04, d, 1, rv);
    if (audio_player_unit_wait_for_response(500)) {
        return (play_status_t)s_received_data[0];
    }
    return AUDIO_PLAYER_STATUS_ERROR;
}

play_status_t audio_player_unit_play_audio(void) {
    uint8_t d[] = {0x01};
    uint8_t rv[] = {0x02, 0x00};
    audio_player_unit_send_command(0x04, d, 1, rv);
    if (audio_player_unit_wait_for_response(500)) {
        return (play_status_t)s_received_data[0];
    }
    return AUDIO_PLAYER_STATUS_ERROR;
}

play_status_t audio_player_unit_pause_audio(void) {
    uint8_t d[] = {0x02};
    uint8_t rv[] = {0x02, 0x00};
    audio_player_unit_send_command(0x04, d, 1, rv);
    if (audio_player_unit_wait_for_response(500)) {
        return (play_status_t)s_received_data[0];
    }
    return AUDIO_PLAYER_STATUS_ERROR;
}

play_status_t audio_player_unit_stop_audio(void) {
    uint8_t d[] = {0x03};
    uint8_t rv[] = {0x02, 0x00};
    audio_player_unit_send_command(0x04, d, 1, rv);
    if (audio_player_unit_wait_for_response(500)) {
        return (play_status_t)s_received_data[0];
    }
    return AUDIO_PLAYER_STATUS_ERROR;
}




uint16_t audio_player_unit_next_audio(void) {
    uint8_t d[]  = {0x05};
    uint8_t rv[] = {0x03, 0x0E};
    audio_player_unit_send_command(0x04, d, 1, rv);
    if (audio_player_unit_wait_for_response(600)) {
        return (uint16_t)(s_received_data[0] << 8 | s_received_data[1]);
    }
    return AUDIO_PLAYER_STATUS_ERROR;
}

uint16_t audio_player_unit_previous_audio(void) {
    uint8_t d[]  = {0x04};
    uint8_t rv[] = {0x03, 0x0E};
    audio_player_unit_send_command(0x04, d, 1, rv);
    if (audio_player_unit_wait_for_response(600)) {
        return (uint16_t)(s_received_data[0] << 8 | s_received_data[1]);
    }
    return AUDIO_PLAYER_STATUS_ERROR;
}

uint16_t audio_player_unit_play_audio_by_index(uint16_t index) {
    uint8_t d[]  = {0x06,
                    (uint8_t)((index >> 8) & 0xFF),
                    (uint8_t)( index       & 0xFF)};
    uint8_t rv[] = {0x03, 0x0E};
    audio_player_unit_send_command(0x04, d, 3, rv);
    if (audio_player_unit_wait_for_response(500)) {
        return (uint16_t)(s_received_data[0] << 8 | s_received_data[1]);
    }
    return AUDIO_PLAYER_STATUS_ERROR;
}



uint8_t audio_player_unit_play_audio_by_name(const char* name) {
    uint8_t buf[32]  = {0};
    buf[0] = 0x07;
    size_t len = strlen(name);
    if (len > 30) len = 30;
    memcpy(&buf[1], name, len);
    uint8_t rv[] = {0x03, 0x0E};
    audio_player_unit_send_command(0x04, buf, len + 1, rv);
    if (audio_player_unit_wait_for_response(500)) {
        return s_received_data[0];
    }
    return (uint8_t)(AUDIO_PLAYER_STATUS_ERROR & 0xFF);
}

void audio_player_unit_decrease_volume(void) {
    uint8_t d[] = {0x03};
    audio_player_unit_send_command(0x06, d, 1, NULL);
    vTaskDelay(pdMS_TO_TICKS(100));
}

void audio_player_unit_increase_volume(void) {
    uint8_t d[] = {0x02};
    audio_player_unit_send_command(0x06, d, 1, NULL);
    vTaskDelay(pdMS_TO_TICKS(100));
}

void audio_player_unit_set_volume(uint8_t volume) {
   uint8_t d[] = {0x01, volume};
    audio_player_unit_send_command(0x06, d, 2, NULL);
    vTaskDelay(pdMS_TO_TICKS(100));
}

uint8_t audio_player_unit_get_volume(void) {
    uint8_t d[]  = {0x00};
    uint8_t rv[] = {0x02, 0x00};
    audio_player_unit_send_command(0x06, d, 1, rv);
    if (audio_player_unit_wait_for_response(600)) {
        return s_received_data[0];
    }
    return (uint8_t)(AUDIO_PLAYER_STATUS_ERROR & 0xFF);
}


storage_device_t audio_player_unit_get_storage_device(void)
{
    uint8_t d[]  = {0x08};
    uint8_t rv[] = {0x02, 0x08};
    audio_player_unit_send_command(0x04, d, 1, rv);
    if (audio_player_unit_wait_for_response(500)) {
        return (storage_device_t)s_received_data[0];
    }
    return AUDIO_PLAYER_STORAGE_DEVICE_ERROR;
}

play_device_t audio_player_unit_get_play_device(void)
{
    uint8_t d[]  = {0x09};
    uint8_t rv[] = {0x02, 0x09};
    audio_player_unit_send_command(0x04, d, 1, rv);
    if (audio_player_unit_wait_for_response(500)) {
        return (play_device_t)s_received_data[0];
    }
    return AUDIO_PLAYER_PLAY_DEVICE_ERROR;
}

uint16_t audio_player_unit_get_total_audio_count(void)

{
    uint8_t d[]  = {0x0D};
    uint8_t rv[] = {0x03, 0x0D};
    audio_player_unit_send_command(0x04, d, 1, rv);
    if (audio_player_unit_wait_for_response(500)) {
        return (uint16_t)(s_received_data[0] << 8 | s_received_data[1]);
    }
    return AUDIO_PLAYER_STATUS_ERROR;
}

uint16_t audio_player_unit_get_current_audio_number(void)
{
    uint8_t d[]  = {0x0E};
    uint8_t rv[] = {0x03, 0x0E};
    audio_player_unit_send_command(0x04, d, 1, rv);
    if (audio_player_unit_wait_for_response(500)) {
        return (uint16_t)(s_received_data[0] << 8 | s_received_data[1]);
    }
    return AUDIO_PLAYER_STATUS_ERROR;
}

void audio_player_unit_play_current_audio_at_time(uint8_t time_min, uint8_t time_sec)
{
    uint8_t d[] = {0x0F, time_min, time_sec};
    audio_player_unit_send_command(0x04, d, 3, NULL);
    vTaskDelay(pdMS_TO_TICKS(100));
}

void audio_player_unit_play_audio_at_time(uint16_t index, uint8_t time_min, uint8_t time_sec)
{
    uint8_t d[] = {0x10,
                   (uint8_t)((index >> 8) & 0xFF),
                   (uint8_t)( index       & 0xFF),
                   time_min, time_sec};
    audio_player_unit_send_command(0x04, d, 5, NULL);
    vTaskDelay(pdMS_TO_TICKS(100));
}

void audio_player_unit_next_directory(void)
{
    uint8_t d[]  = {0x13};
    uint8_t rv[] = {0x03, 0x0E};
    audio_player_unit_send_command(0x04, d, 1, rv);
    vTaskDelay(pdMS_TO_TICKS(100));
}

void audio_player_unit_previous_directory(void)
{
    uint8_t d[]  = {0x12};
    uint8_t rv[] = {0x03, 0x0E};
    audio_player_unit_send_command(0x04, d, 1, rv);
    vTaskDelay(pdMS_TO_TICKS(100));
}

void audio_player_unit_end_audio(void)
{
    uint8_t d[] = {0x14};
    audio_player_unit_send_command(0x04, d, 1, NULL);
    vTaskDelay(pdMS_TO_TICKS(100));
}

uint16_t audio_player_unit_select_audio_index(uint16_t audio_num)
{
    uint8_t d[]  = {0x16,
                    (uint8_t)((audio_num >> 8) & 0xFF),
                    (uint8_t)( audio_num       & 0xFF)};
    uint8_t rv[] = {0x03, 0x0E};
    audio_player_unit_send_command(0x04, d, 3, rv);
    if (audio_player_unit_wait_for_response(600)) {
        return (uint16_t)(s_received_data[0] << 8 | s_received_data[1]);
    }
    return AUDIO_PLAYER_STATUS_ERROR;
}

uint16_t audio_player_unit_get_current_path_file_count(void)
{
    uint8_t d[]  = {0x18};
    uint8_t rv[] = {0x03, 0x18};
    audio_player_unit_send_command(0x04, d, 1, rv);
    if (audio_player_unit_wait_for_response(500)) {
        return (uint16_t)(s_received_data[0] << 8 | s_received_data[1]);
    }
    return AUDIO_PLAYER_STATUS_ERROR;
}

void audio_player_unit_get_total_play_time(uint8_t* buffer)
{
    uint8_t d[]  = {0x00};
    uint8_t rv[] = {0x04, 0x00};
    audio_player_unit_send_command(0x05, d, 1, rv);
    if (audio_player_unit_wait_for_response(500) && s_received_data_len >= 3) {
        memcpy(buffer, s_received_data, 3);
    }
}

void audio_player_unit_repeat_at_time(uint8_t start_min, uint8_t start_sec,
                                      uint8_t end_min,   uint8_t end_sec)
{
    uint8_t d[] = {0x00, start_min, start_sec, end_min, end_sec};
    audio_player_unit_send_command(0x08, d, 5, NULL);
    vTaskDelay(pdMS_TO_TICKS(100));
}

void audio_player_unit_end_repeat(void)
{
    uint8_t d[] = {0x01};
    audio_player_unit_send_command(0x08, d, 1, NULL);
    vTaskDelay(pdMS_TO_TICKS(100));
}

play_mode_t audio_player_unit_get_play_mode(void)
{
    uint8_t d[]  = {0x00};
    uint8_t rv[] = {0x02, 0x00};
    audio_player_unit_send_command(0x0B, d, 1, rv);
    if (audio_player_unit_wait_for_response(500)) {
        return (play_mode_t)s_received_data[0];
    }
    return AUDIO_PLAYER_MODE_ERROR;
}

void audio_player_unit_set_play_mode(play_mode_t mode)
{
    uint8_t d[] = {0x01, mode};
    audio_player_unit_send_command(0x0B, d, 2, NULL);
    vTaskDelay(pdMS_TO_TICKS(100));
}

void audio_player_unit_start_combine_play(uint8_t mode, uint8_t* input_data, size_t data_len)
{
    if (data_len > 30) {
        return;
    }
    uint8_t buf[32] = {0};
    buf[0] = mode;
    memcpy(&buf[1], input_data, data_len);
    audio_player_unit_send_command(0x0C, buf, data_len + 1, NULL);
    vTaskDelay(pdMS_TO_TICKS(100));
}

void audio_player_unit_end_combine_play(void)
{
    uint8_t d[] = {0x02};
    audio_player_unit_send_command(0x0C, d, 1, NULL);
    vTaskDelay(pdMS_TO_TICKS(100));
}

bool audio_player_unit_into_sleep_mode(void)
{
    // 直接发送特殊帧进入睡眠
    uint8_t msg[] = {0x0D, 0xF3, 0x01, 0x01, 0x02};
    uart_write_bytes(s_uart_num, (const char*)msg, sizeof(msg));
    return true;
}