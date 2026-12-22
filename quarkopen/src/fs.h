/* fs.h - FUSE 文件系统层 */
#ifndef QM_FS_H
#define QM_FS_H

#include <signal.h>

#include "quark.h"
#include "util.h"

/* stop：外部设置的停止标志（信号处理函数里只置位）。
 * 主循环每 500ms 用 poll 检查一次，置位后走正常清理流程退出，
 * 不再依赖 umount 触发 ENODEV。 */
int qm_fs_run(const qm_config *cfg, qquark *q, const volatile sig_atomic_t *stop);

#endif
