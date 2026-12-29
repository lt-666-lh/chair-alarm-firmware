/**
 * ota_updater.h - 远程升级（HTTPS + 机构系统版本接口）
 *
 * 流程：联网且对时后 → 带 HMAC 签名查询最新版本 → 版本号变大则下载固件
 *       → 写入备用 OTA 分区 → 切换启动分区 → 重启。
 *
 * 安全网（不需要后台给校验值）：
 *   - esp_https_ota_finish() 内部会校验镜像头 + 镜像 SHA-256，坏包不会生效
 *   - 打开 CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE 后，新固件启动失败会自动回滚
 *     （由 ota_updater_confirm_healthy() 在稳定运行 60 秒后确认）
 */
#pragma once

#include "esp_err.h"
#include <stdint.h>
uint32_t ota_sleep_budget_s(void);

/* 启动 OTA 后台任务（立即返回；任务内部等联网+对时） */
esp_err_t ota_updater_start(void);

/* 主循环每秒调用：新固件稳定运行 60 秒后标记有效，取消自动回滚 */
void ota_updater_confirm_healthy(void);
