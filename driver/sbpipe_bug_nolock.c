// SPDX-License-Identifier: GPL-2.0
/*
 * Biến thể CỐ Ý SAI của sbpipe: bỏ hoàn toàn mutex.
 * Chỉ dùng để chứng minh bộ test phát hiện được race condition.
 * KHÔNG dùng làm driver thật.
 */
#define SBPIPE_BUG_NOLOCK 1
#include "sbpipe.c"
