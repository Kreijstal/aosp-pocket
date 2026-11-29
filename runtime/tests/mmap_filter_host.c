// SPDX-License-Identifier: GPL-3.0-only
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
// The production fragment targets AArch64, even when this test runs on x86.
#define __NR_mmap 222
#define FILTER_MARKER 0x42
#include "../loader/mmap_filter.h"
static uint32_t run(uint32_t nr,uint64_t flags) {
    uint32_t accumulator=nr;
    for(unsigned pc=0;pc<sizeof(pocket_mmap_filter)/sizeof(*pocket_mmap_filter);pc++) {
        struct sock_filter op=pocket_mmap_filter[pc];
        switch(op.code) {
        case BPF_JMP|BPF_JEQ|BPF_K:pc+=accumulator==op.k?op.jt:op.jf;break;
        case BPF_JMP|BPF_JSET|BPF_K:pc+=(accumulator&op.k)?op.jt:op.jf;break;
        case BPF_LD|BPF_W|BPF_ABS:assert(op.k==offsetof(struct seccomp_data,args[3]));accumulator=(uint32_t)flags;break;
        case BPF_RET|BPF_K:return op.k;
        default:assert(0);
        }
    }
    assert(accumulator==nr);return 0;
}
int main(void) {
    unsigned checks=0;
    for(uint32_t nr=0;nr<512;nr++)for(unsigned flags=0;flags<256;flags++) {
        uint32_t expected=nr!=222?0:(flags&MAP_ANONYMOUS)?SECCOMP_RET_ALLOW:SECCOMP_RET_TRAP|FILTER_MARKER;
        assert(run(nr,flags)==expected);
        assert(run(nr,((uint64_t)0xffffffff<<32)|flags)==expected);checks+=2;
    }
    printf("PASS: %u mmap filter cases\n",checks);return 0;
}
