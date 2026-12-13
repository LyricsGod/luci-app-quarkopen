/* fs.h - FUSE 文件系统层 */
#ifndef QM_FS_H
#define QM_FS_H

#include "quark.h"
#include "util.h"

int qm_fs_run(const qm_config *cfg, qquark *q);

#endif
