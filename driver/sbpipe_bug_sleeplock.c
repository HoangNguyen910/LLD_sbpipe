// SPDX-License-Identifier: GPL-2.0
/*
 * Biến thể CỐ Ý SAI của sbpipe: read()/write() ngủ trên wait queue trong khi
 * vẫn giữ dev->lock, mà phía đánh thức lại cần chính lock đó -> deadlock.
 * Chỉ dùng để chứng minh bộ test phát hiện được lỗi. KHÔNG dùng làm driver thật.
 */
#define SBPIPE_BUG_SLEEP_LOCKED 1
#include "sbpipe.c"
