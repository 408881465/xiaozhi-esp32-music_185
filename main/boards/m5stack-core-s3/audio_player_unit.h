#ifndef AUDIO_PLAYER_UNIT_H
#define AUDIO_PLAYER_UNIT_H

#include "driver/uart.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"    // 用于UART事件队列
#include "freertos/semphr.h"   // 用于响应信号量
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// 串口波特率
#define UNIT_AUDIOPLAYER_BAUD 9600

// 返回值错误码
// #define AUDIO_PLAYER_STATUS_ERROR           0xFF
// #define AUDIO_PLAYER_STORAGE_DEVICE_ERROR   0xFF
// #define AUDIO_PLAYER_PLAY_DEVICE_ERROR      0xFF
// #define AUDIO_PLAYER_MODE_ERROR             0xFF

// Uncomment to enable debug output
#define UNIT_AUDIOPLAYER_DEBUG

typedef enum {
    AUDIO_PLAYER_MODE_ALL_LOOP = 0,  // 00: Play all tracks in order, loop after finishing
    AUDIO_PLAYER_MODE_SINGLE_LOOP,   // 01: Loop the current track
    AUDIO_PLAYER_MODE_FOLDER_LOOP,   // 02: Loop all tracks in the current folder
    AUDIO_PLAYER_MODE_RANDOM,        // 03: Play tracks randomly from the entire disk
    AUDIO_PLAYER_MODE_SINGLE_STOP,   // 04: Play current track once and stop
    AUDIO_PLAYER_MODE_ALL_ONCE,      // 05: Play all tracks in order once, then stop
    AUDIO_PLAYER_MODE_FOLDER_ONCE,   // 06: Play all tracks in the current folder once, then stop
    AUDIO_PLAYER_MODE_ERROR = 0xFF,  // Error value for play_mode_t return types
} play_mode_t;

typedef enum {
    AUDIO_PLAYER_STATUS_STOPPED = 0,
    AUDIO_PLAYER_STATUS_PLAYING,
    AUDIO_PLAYER_STATUS_PAUSED,
    AUDIO_PLAYER_STATUS_ERROR = 0xFF,  // Error value for play_status_t return types
} play_status_t;

typedef enum {
    AUDIO_PLAYER_STORAGE_DEVICE_UDISK = 1,
    AUDIO_PLAYER_STORAGE_DEVICE_SD,
    AUDIO_PLAYER_STORAGE_DEVICE_FLASH,
    AUDIO_PLAYER_STORAGE_DEVICE_UDISK_OR_SD,
    AUDIO_PLAYER_STORAGE_DEVICE_FLASH_OR_UDISK,
    AUDIO_PLAYER_STORAGE_DEVICE_FLASH_OR_SD,
    AUDIO_PLAYER_STORAGE_DEVICE_ERROR = 0xFF,  // Error value for storage_device_t return types
} storage_device_t;

typedef enum {
    AUDIO_PLAYER_PLAY_DEVICE_UDISK = 0,
    AUDIO_PLAYER_PLAY_DEVICE_SD,
    AUDIO_PLAYER_PLAY_DEVICE_FLASH,
    AUDIO_PLAYER_PLAY_DEVICE_ERROR = 0xFF,  // Error value for play_device_t return types
} play_device_t;


// 存储设备：SD 卡
// #define AUDIO_PLAYER_STORAGE_DEVICE_SD      0x02

// 类型定义
// typedef uint8_t play_status_t;
// typedef uint8_t storage_device_t;
// typedef uint8_t play_device_t;
// typedef uint8_t play_mode_t;

/**
 * @brief 初始化 AudioPlayerUnit，配置 UART 并创建事件处理任务。
 * @param uart_num 使用的 UART 端口号 (UART_NUM_0/UART_NUM_1/...)
 * @param tx_io_num TX 引脚 GPIO 编号
 * @param rx_io_num RX 引脚 GPIO 编号
 * @return true 成功；false 失败
 */
bool audio_player_unit_begin(uart_port_t uart_num, int tx_io_num, int rx_io_num);

/**
 * @brief 等待上一条命令的应答帧到达。
 *        此函数会阻塞调用任务，直到收到有效应答或超时。
 * @param timeout_ms 最长等待时间（毫秒）
 * @return true 收到有效应答；false 超时或校验失败
 */
bool audio_player_unit_wait_for_response(uint32_t timeout_ms);

// 以下为各项功能接口，均基于 send_command + wait_for_response 或者直接发送命令

/**
 * @brief 检查播放器当前状态。
 * @return 播放状态码，AUDIO_PLAYER_STATUS_ERROR 表示错误。
 */
play_status_t audio_player_unit_check_play_status(void);

/**
 * @brief 播放当前音频。
 * @return 播放状态码，AUDIO_PLAYER_STATUS_ERROR 表示错误。
 */
play_status_t audio_player_unit_play_audio(void);

/**
 * @brief 暂停当前音频。
 * @return 播放状态码，AUDIO_PLAYER_STATUS_ERROR 表示错误。
 */
play_status_t audio_player_unit_pause_audio(void);

/**
 * @brief 停止当前音频播放。
 * @return 播放状态码，AUDIO_PLAYER_STATUS_ERROR 表示错误。
 */
play_status_t audio_player_unit_stop_audio(void);

/**
 * @brief 播放下一首音频。
 * @return 新的音频索引，0xFF 表示错误。
 */
uint16_t audio_player_unit_next_audio(void);

/**
 * @brief 播放上一首音频。
 * @return 新的音频索引，0xFF 表示错误。
 */
uint16_t audio_player_unit_previous_audio(void);

/**
 * @brief 根据索引播放指定音频。
 * @param index 音频索引（从1开始）。
 * @return 播放的音频索引，0xFF 表示错误。
 */
uint16_t audio_player_unit_play_audio_by_index(uint16_t index);

/**
 * @brief 根据文件名播放指定音频。
 * @param name 音频文件名（不含路径和扩展名）。
 * @return 播放结果状态码，0xFF 表示错误。
 */
uint8_t audio_player_unit_play_audio_by_name(const char* name);

/**
 * @brief 降低音量。
 */
void audio_player_unit_decrease_volume(void);

/**
 * @brief 增加音量。
 */
void audio_player_unit_increase_volume(void);

/**
 * @brief 设置音量。
 * @param volume 音量值 (0-30)。
 */
void audio_player_unit_set_volume(uint8_t volume);

/**
 * @brief 获取当前音量。
 * @return 当前音量值 (0-30)，0xFF 表示错误。
 */
uint8_t audio_player_unit_get_volume(void);

/**
 * @brief 获取存储设备中的音频总数。
 * @return 音频总数，0xFF 表示错误。
 */
uint16_t audio_player_unit_get_total_audio_count(void);

/**
 * @brief 获取当前播放音频的索引。
 * @return 当前音频索引，0xFF 表示错误。
 */
uint16_t audio_player_unit_get_current_audio_number(void);

/**
 * @brief 获取当前播放音频的文件名。
 * @param name_buf 用于存储文件名的缓冲区。
 * @param buf_len 缓冲区最大长度。
 * @return 实际写入缓冲区的字节数（不包括终止符），0表示错误。
 */
uint8_t audio_player_unit_get_current_audio_name(char* name_buf, size_t buf_len);

/**
 * @brief 获取当前使用的存储设备。
 * @return 存储设备类型，AUDIO_PLAYER_STORAGE_DEVICE_ERROR 表示错误。
 */
storage_device_t audio_player_unit_get_storage_device(void);

/**
 * @brief 获取当前播放模式。
 * @return 播放模式类型，AUDIO_PLAYER_MODE_ERROR 表示错误。
 */
play_mode_t audio_player_unit_get_play_mode(void);

/**
 * @brief 设置播放模式。
 * @param mode 播放模式。
 */
void audio_player_unit_set_play_mode(play_mode_t mode);

/**
 * @brief 开始组合播放模式。
 * @param mode 组合播放模式类型。
 * @param input_data 组合播放数据。
 * @param data_len 数据长度。
 */
void audio_player_unit_start_combine_play(uint8_t mode, uint8_t* input_data, size_t data_len);

/**
 * @brief 结束组合播放模式。
 */
void audio_player_unit_end_combine_play(void);

/**
 * @brief 使播放器进入睡眠模式。
 * @return true 成功；false 失败。
 */
bool audio_player_unit_into_sleep_mode(void);

#ifdef __cplusplus
}
#endif

#endif // AUDIO_PLAYER_UNIT_H
