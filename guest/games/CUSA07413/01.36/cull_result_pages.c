/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "shad_site.h"
#include "shad_guest.h"

/* The two native views keep their original size and stride. Only the
 * allocation backing each view needs to own its first and last 4 KiB page. */
void gow4_cull_result_page(ShadSiteContext* ctx) {
    const unsigned int logical_size = 262136;
    const unsigned int page_size = 4096;
    const shad_u64 owner = ctx->gpr->rbx;
    const shad_u64 view = ctx->gpr->r14;

    /* Reproduce both displaced MOVs even if the view layout changes. */
    ctx->gpr->rsi = logical_size;
    ctx->gpr->rdx = 16;
    if (!owner || (view != owner + 0x88 && view != owner + 0x118)) {
        shad_sdk_log(2, 0);
        return;
    }
    const unsigned int* layout = (const unsigned int*)(view + 8);
    if (layout[0] != logical_size || layout[1] != 4) {
        shad_sdk_log(2, 0);
        return;
    }
    ctx->gpr->rsi = (logical_size + page_size - 1) & ~(page_size - 1);
    ctx->gpr->rdx = page_size;
    shad_sdk_log(1, view == owner + 0x118);
}
