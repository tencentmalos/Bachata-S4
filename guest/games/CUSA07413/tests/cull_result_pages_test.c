/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "shad_site.h"

#include <assert.h>
#include <string.h>

static shad_u64 last_tag;
static shad_i64 last_value;

shad_u64 shad_sdk_log(shad_u64 tag, shad_i64 value) {
    last_tag = tag;
    last_value = value;
    return 0;
}

#include "../01.36/cull_result_pages.c"

static void check(unsigned offset, unsigned size, unsigned stride, int null_owner, int aligned) {
    unsigned int object[96] = {0};
    object[(offset + 8) / 4] = size;
    object[(offset + 12) / 4] = stride;
    unsigned int before[96];
    memcpy(before, object, sizeof(object));

    ShadEntryGpr regs;
    memset(&regs, 0x5a, sizeof(regs));
    regs.rbx = null_owner ? 0 : (shad_u64)object;
    regs.r14 = (shad_u64)object + offset;
    ShadEntryGpr expected = regs;
    expected.rsi = aligned ? 262144 : 262136;
    expected.rdx = aligned ? 4096 : 16;
    ShadSiteContext ctx = {.gpr = &regs};
    last_tag = 0;
    gow4_cull_result_page(&ctx);
    assert(last_tag == (aligned ? 1u : 2u));
    assert(last_value == (aligned && offset == 0x118));
    assert(memcmp(&regs, &expected, sizeof(regs)) == 0);
    assert(memcmp(object, before, sizeof(object)) == 0);
}

int main(void) {
    check(0x88, 262136, 4, 0, 1);
    check(0x118, 262136, 4, 0, 1);
    check(0x90, 262136, 4, 0, 0);
    check(0x88, 262144, 4, 0, 0);
    check(0x118, 262136, 8, 0, 0);
    check(0x88, 262136, 4, 1, 0);
}
