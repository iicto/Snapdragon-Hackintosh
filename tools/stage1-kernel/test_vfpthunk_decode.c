/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* 独立镜像验证 0073 中 arm64e vfpthunk 指令序列解析逻辑 */
static int decode_vfpthunk(const uint32_t *insns, uint16_t *out_vptr_disc,
                           uint16_t *out_entity_hash, size_t *out_off_ldr)
{
    if (!insns) return 0;
    if (insns[0] == 0xf9400010u &&
        insns[1] == 0xaa0003f1u &&
        (insns[2] & 0xffe0001fu) == 0xf2e00011u &&
        insns[3] == 0xdac11a30u &&
        insns[4] == 0xaa1003f1u &&
        insns[5] == 0xdac147f1u &&
        insns[6] == 0xeb11021fu &&
        insns[7] == 0x54000040u &&
        insns[8] == 0xd4388e40u &&
        (insns[9] & 0xff8003e0u) == 0x91000200u &&
        (insns[10] & 0xffc003e0u) == 0xf9400200u) {
        uint32_t reg_a = insns[9] & 0x1fu;
        uint32_t reg_b = insns[10] & 0x1fu;
        size_t off_add = (size_t)(((insns[9] >> 10) & 0xfffu) <<
            (((insns[9] >> 22) & 1u) ? 12 : 0));
        size_t off_ldr = (size_t)(((insns[10] >> 10) & 0xfffu) * 8u);
        if (off_add == off_ldr &&
            insns[11] == (0xaa0003f0u | (reg_a << 16)) &&
            (insns[12] & 0xffe0001fu) == 0xf2e00010u &&
            insns[13] == (0xd71f0810u | (reg_b << 5))) {
            *out_vptr_disc = (uint16_t)((insns[2] >> 5) & 0xffffu);
            *out_entity_hash = (uint16_t)((insns[12] >> 5) & 0xffffu);
            *out_off_ldr = off_ldr;
            return 1;
        }
    }
    return 0;
}

int main(void)
{
    /* 合成合法的 arm64e vfpthunk：vptr_disc=0x1234, off=0x28(5*8), entity_hash=0xABCD, reg_a=x17, reg_b=x16 */
    const uint32_t valid[14] = {
        0xf9400010u, 0xaa0003f1u,
        0xf2e00011u | (0x1234u << 5),
        0xdac11a30u, 0xaa1003f1u, 0xdac147f1u, 0xeb11021fu, 0x54000040u, 0xd4388e40u,
        0x91000200u | (0x28u << 10) | 17u,
        0xf9400200u | (0x5u << 10) | 16u,
        0xaa0003f0u | (17u << 16),
        0xf2e00010u | (0xABCDu << 5),
        0xd71f0810u | (16u << 5),
    };
    uint16_t vptr = 0, ent = 0;
    size_t off = 0;
    assert(decode_vfpthunk(valid, &vptr, &ent, &off) == 1);
    assert(vptr == 0x1234u && ent == 0xABCDu && off == 0x28u);

    /* 非法偏移不匹配应拒绝 */
    uint32_t bad[14];
    for (int i = 0; i < 14; ++i) bad[i] = valid[i];
    bad[9] = 0x91000200u | (0x30u << 10) | 17u;
    assert(decode_vfpthunk(bad, &vptr, &ent, &off) == 0);

    puts("test_vfpthunk_decode: PASS");
    return 0;
}
