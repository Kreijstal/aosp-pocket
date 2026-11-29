// SPDX-License-Identifier: GPL-3.0-only
// Anonymous mmap has no pathname or descriptor to translate. File mappings
// still enter the loader for CE executable copies and virtual proc files.
static const struct sock_filter pocket_mmap_filter[]={
    BPF_JUMP(BPF_JMP|BPF_JEQ|BPF_K,__NR_mmap,0,4),
    BPF_STMT(BPF_LD|BPF_W|BPF_ABS,offsetof(struct seccomp_data,args[3])),
    BPF_JUMP(BPF_JMP|BPF_JSET|BPF_K,MAP_ANONYMOUS,0,1),
    BPF_STMT(BPF_RET|BPF_K,SECCOMP_RET_ALLOW),
    BPF_STMT(BPF_RET|BPF_K,SECCOMP_RET_TRAP|FILTER_MARKER),
};
