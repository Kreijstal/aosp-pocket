// SPDX-License-Identifier: GPL-3.0-only
// Freestanding ELF interpreter: no libc, TLS, dynamic dependencies or tracer.
// This supplies compatibility inside the host app sandbox, not isolation.
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/syscall.h>
#include <ucontext.h>

#define LOADER_BASE 0x5000000000ULL
#define LOADER_WINDOW 0x200000ULL
#define PATH_LIMIT 4096
#define MAX_PHDR 64
#define FILTER_MARKER 0x504c
#define PROBE_INPUT 0x504c1001UL
#define PROBE_OUTPUT 0x504c1002UL
#define CONTROL_INPUT 0x504c2001UL
#define STATE_LIMIT 640
#define PREINIT_NODE "/sbin/.magisk/device/preinit"

struct PocketLoaderConfig { char magic[8],root[1024],interpreter[1024],linker[1024]; };
__attribute__((section(".pocket_config"),used))
struct PocketLoaderConfig pocket_loader_config={.magic="PCKELF01"};
static size_t root_size;
static size_t page_size;
static unsigned host_uid;
static dev_t proc_dev;
static int external_files_enabled;
static int external_namespace_enabled;
static int plain_media_enabled;
static int guest_identity,data_alias,module_view,denylist_view,readonly_view;
static int network_identity_enabled;
// Android12L IVold REMOUNT_MODE_*; selected by zygote before dropping UID0.
static unsigned external_storage_mode;
static unsigned guest_groups[64],guest_group_count;
static unsigned guest_uid[3],guest_gid[3];
// Set when this loader runs as the program itself for an unprepared ELF.
static char exec_target[PATH_LIMIT];
static const char* exec_request;
extern long pocket_raw_syscall(long,long,long,long,long,long,long);
extern long pocket_filter_probe(long);
extern void pocket_restore_rt(void);

// Compiler-generated structure copies must also stay independent of libc/TLS.
void* memcpy(void* d,const void* s,size_t n) {
    unsigned char* a=d;const unsigned char* b=s;for(size_t i=0;i<n;i++)a[i]=b[i];return d;
}
void* memset(void* d,int v,size_t n) {unsigned char* a=d;for(size_t i=0;i<n;i++)a[i]=(unsigned char)v;return d;}
static size_t length(const char* s,size_t limit) {size_t i=0;while(i<limit && s[i])i++;return i;}
static int equal(const char* a,const char* b,size_t n) {for(size_t i=0;i<n;i++)if(a[i]!=b[i])return 0;return 1;}
static long raw(long nr,long a,long b,long c,long d,long e,long f) {return pocket_raw_syscall(nr,a,b,c,d,e,f);}
#define SCRATCH_SLOTS 32
#define SCRATCH_SLOT_SIZE (96*1024)
static uintptr_t scratch_arena;
static uint32_t scratch_used_mask;
static void scratch_init(void) {
    long mem=raw(__NR_mmap,0,(long)(SCRATCH_SLOTS*SCRATCH_SLOT_SIZE),PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if(mem>0) {
        scratch_arena=(uintptr_t)mem;
        scratch_used_mask=0;
    }
}
static char* scratch_alloc(size_t size,int* slot_out) {
    *slot_out=-1;
    if(scratch_arena && size<=SCRATCH_SLOT_SIZE) {
        uint32_t mask=__atomic_load_n(&scratch_used_mask,__ATOMIC_ACQUIRE);
        while(mask!=~0U) {
            unsigned i=(unsigned)__builtin_ctz(~mask);
            if(__atomic_compare_exchange_n(&scratch_used_mask,&mask,mask|(1U<<i),1,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
                *slot_out=(int)i;
                return (char*)(scratch_arena+(uintptr_t)i*SCRATCH_SLOT_SIZE);
            }
        }
    }
    long mem=raw(__NR_mmap,0,(long)size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    return mem<0?NULL:(char*)mem;
}
static void scratch_free(char* ptr,size_t size,int slot) {
    if(!ptr)return;
    if(slot>=0)__atomic_fetch_and(&scratch_used_mask,~(1U<<(unsigned)slot),__ATOMIC_RELEASE);
    else raw(__NR_munmap,(long)ptr,(long)size,0,0,0,0);
}
__attribute__((noreturn)) static void fail(const char* message,long code) {
    raw(__NR_write,2,(long)"POCKET_LOADER_FAIL ",19,0,0,0);
    raw(__NR_write,2,(long)message,length(message,256),0,0,0);
    char number[32];size_t n=sizeof(number);number[--n]='\n';
    unsigned long value=code<0?(unsigned long)-code:(unsigned long)code;
    do {number[--n]='0'+value%10;value/=10;}while(value);
    if(code<0)number[--n]='-';number[--n]=' ';
    raw(__NR_write,2,(long)(number+n),sizeof(number)-n,0,0,0);
    raw(__NR_exit_group,125,0,0,0,0,0);for(;;){}
}
static int prefix(const char* path,const char* p,size_t size) {
    return equal(path,p,size) && (!path[size] || path[size]=='/');
}
static long copy_path_pipe(char out[PATH_LIMIT],uintptr_t address) {
    int pipes[2];long result=raw(__NR_pipe2,(long)pipes,O_CLOEXEC,0,0,0,0);
    if(result<0)return result;
    size_t used=0;result=-ENAMETOOLONG;
    while(used<PATH_LIMIT) {
        size_t count=page_size-((address+used)&(page_size-1));
        if(count>PATH_LIMIT-used)count=PATH_LIMIT-used;
        long written=raw(__NR_write,pipes[1],address+used,count,0,0,0);
        if(written<=0) {result=written<0?written:-EFAULT;break;}
        long got=raw(__NR_read,pipes[0],(long)(out+used),written,0,0,0);
        if(got!=written) {result=got<0?got:-EIO;break;}
        for(long i=0;i<got;i++)if(!out[used+(size_t)i]) {result=(long)used+i;goto done;}
        used+=(size_t)got;
        if((size_t)written<count) {result=-EFAULT;break;}
    }
done:raw(__NR_close,pipes[0],0,0,0,0,0);raw(__NR_close,pipes[1],0,0,0,0,0);return result;
}
static long copy_path(char out[PATH_LIMIT],uintptr_t address) {
    if(address>UINTPTR_MAX-PATH_LIMIT)return -EFAULT;
    long pid=raw(__NR_getpid,0,0,0,0,0,0);
    size_t used=0;
    while(used<PATH_LIMIT) {
        size_t count=page_size-((address+used)&(page_size-1));
        if(!used && count>256)count=256;
        if(count>PATH_LIMIT-used)count=PATH_LIMIT-used;
        struct iovec local={out+used,count};
        struct iovec remote={(void*)(address+used),count};
        long got=raw(__NR_process_vm_readv,pid,(long)&local,1,(long)&remote,1,0);
        if(got==-ENOSYS || got==-EPERM || got==-EACCES)return copy_path_pipe(out,address);
        if(got<=0)return got<0?got:-EFAULT;
        for(long i=0;i<got;i++)if(!out[used+(size_t)i])return (long)used+i;
        used+=(size_t)got;
        if((size_t)got<count)return -EFAULT;
    }
    return -ENAMETOOLONG;
}
static long copy_to_user_pipe(uintptr_t address,const char* bytes,size_t size) {
    int pipes[2];long result=raw(__NR_pipe2,(long)pipes,O_CLOEXEC,0,0,0,0);
    if(result<0)return result;
    result=raw(__NR_write,pipes[1],(long)bytes,size,0,0,0);
    if(result==(long)size)result=raw(__NR_read,pipes[0],address,size,0,0,0);
    else if(result>=0)result=-EIO;
    raw(__NR_close,pipes[0],0,0,0,0,0);raw(__NR_close,pipes[1],0,0,0,0,0);return result;
}
// process_vm_writev uses FOLL_WRITE (without FOLL_FORCE), so read-only pages
// return -EFAULT just like read(2) from a pipe, avoiding 5 syscalls per copy.
static long copy_to_user(uintptr_t address,const char* bytes,size_t size) {
    if(!size)return 0;
    if(address>UINTPTR_MAX-size)return -EFAULT;
    long pid=raw(__NR_getpid,0,0,0,0,0,0);
    struct iovec local={(void*)bytes,size};
    struct iovec remote={(void*)address,size};
    long got=raw(__NR_process_vm_writev,pid,(long)&local,1,(long)&remote,1,0);
    if(got==(long)size)return got;
    if(got==-ENOSYS || got==-EPERM || got==-EACCES)return copy_to_user_pipe(address,bytes,size);
    return got<0?got:-EFAULT;
}
// Latched once published. The Manager and Magisk setup remove a previous
// boot's marker before init, so an incomplete tree never becomes active.
static void module_view_check(void) {
    if(denylist_view){module_view=0;return;}
    if(module_view)return;
    char path[1280];struct stat st;const char marker[]="/.pocket-module-view/ready";
    memcpy(path,pocket_loader_config.root,root_size);memcpy(path+root_size,marker,sizeof(marker));
    module_view=raw(__NR_newfstatat,AT_FDCWD,(long)path,(long)&st,AT_SYMLINK_NOFOLLOW,0,0)==0 && S_ISREG(st.st_mode);
}
static long map_path(const char*,char[PATH_LIMIT]);
static const char* visible_path(char*);
#include "denylist_view.h"
#include "path_map.h"
// Bounded kernel-mediated copies: never dereference an application pointer in
// the handler. Small records stay below PIPE_BUF so a pipe cannot deadlock.
static long copy_from_user_pipe(void* out,uintptr_t source,size_t size) {
    int pipes[2];long result=raw(__NR_pipe2,(long)pipes,O_CLOEXEC,0,0,0,0);
    if(result<0)return result;
    result=raw(__NR_write,pipes[1],source,size,0,0,0);
    if(result==(long)size)result=raw(__NR_read,pipes[0],(long)out,size,0,0,0);
    else if(result>=0)result=-EFAULT;
    raw(__NR_close,pipes[0],0,0,0,0,0);raw(__NR_close,pipes[1],0,0,0,0,0);
    return result==(long)size?0:result;
}
static long copy_from_user(void* out,uintptr_t source,size_t size) {
    if(size>PATH_LIMIT || source>UINTPTR_MAX-size)return -EFAULT;
    if(!size)return 0;
    long pid=raw(__NR_getpid,0,0,0,0,0,0);
    struct iovec local={out,size};
    struct iovec remote={(void*)source,size};
    long got=raw(__NR_process_vm_readv,pid,(long)&local,1,(long)&remote,1,0);
    if(got==(long)size)return 0;
    if(got==-ENOSYS || got==-EPERM || got==-EACCES)return copy_from_user_pipe(out,source,size);
    return got<0?got:-EFAULT;
}
#include "external_visible_path.h"
static const char* visible_path(char* value) {
    const char* external=external_lower_visible_path(value);if(external)return external;
    if(prefix(value,pocket_loader_config.root,root_size)) {
        if(!value[root_size])return "/";
        if(data_alias && prefix(value+root_size,"/system-data",12)) {
            size_t tail=length(value+root_size+12,PATH_LIMIT-root_size-12);
            // Move downwards in place, retaining the guest /data prefix.
            for(size_t i=0;i<=tail;i++)value[root_size+5+i]=value[root_size+12+i];
            memcpy(value+root_size,"/data",5);
        }
        if(prefix(value+root_size,"/.pocket-module-view",20) &&
           (prefix(value+root_size+20,"/system",7) || prefix(value+root_size+20,"/vendor",7)))
            return value+root_size+20;
        return value+root_size;
    }
    return value;
}
struct Owner {unsigned magic,uid,gid;};
static void owner_path(const struct stat* st,char path[PATH_LIMIT]) {
    memcpy(path,pocket_loader_config.root,root_size);size_t at=root_size;
    const char tail[]="/.pocket-owner/";memcpy(path+at,tail,sizeof(tail)-1);at+=sizeof(tail)-1;
    unsigned long values[2]={(unsigned long)st->st_dev,(unsigned long)st->st_ino};
    for(unsigned i=0;i<2;i++) {for(int j=15;j>=0;j--)path[at++]="0123456789abcdef"[(values[i]>>(j*4))&15];path[at++]='-';}
    path[at-1]=0;
}
static int app_owned(const struct stat* st) {return st->st_uid==host_uid;}
#define OWNER_CACHE_SLOTS 512
struct OwnerCacheEntry {uint64_t dev,ino;uint32_t uid,gid,seq;};
static struct OwnerCacheEntry owner_cache[OWNER_CACHE_SLOTS];
static unsigned owner_cache_slot(uint64_t dev,uint64_t ino) {
    return (unsigned)(((dev*11400714819323198485ULL)^(ino*14029467366897019727ULL))&(OWNER_CACHE_SLOTS-1));
}
__attribute__((noinline)) static void owner_read_cached(struct stat* st,int cacheable_ro) {
    if(!guest_identity || !app_owned(st))return;
    unsigned idx=owner_cache_slot((uint64_t)st->st_dev,(uint64_t)st->st_ino);
    struct OwnerCacheEntry* e=&owner_cache[idx];
    uint32_t s1=__atomic_load_n(&e->seq,__ATOMIC_ACQUIRE);
    if(s1 && !(s1&1U)) {
        uint64_t dev=e->dev,ino=e->ino;uint32_t uid=e->uid,gid=e->gid;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if(__atomic_load_n(&e->seq,__ATOMIC_RELAXED)==s1 && dev==(uint64_t)st->st_dev && ino==(uint64_t)st->st_ino) {
            st->st_uid=uid;st->st_gid=gid;return;
        }
    }
    char path[1280];owner_path(st,path);struct Owner owner;
    long fd=raw(__NR_openat,AT_FDCWD,(long)path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW,0,0,0);
    long size=fd<0?fd:raw(__NR_read,fd,(long)&owner,sizeof(owner),0,0,0);
    if(fd>=0)raw(__NR_close,fd,0,0,0,0,0);
    unsigned uid=size==sizeof(owner) && owner.magic==0x504f434b?owner.uid:0;
    unsigned gid=size==sizeof(owner) && owner.magic==0x504f434b?owner.gid:0;
    st->st_uid=uid;st->st_gid=gid;
    if(cacheable_ro) {
        uint32_t s=__atomic_load_n(&e->seq,__ATOMIC_RELAXED);
        if(!(s&1U) && __atomic_compare_exchange_n(&e->seq,&s,s+1,0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) {
            e->dev=(uint64_t)st->st_dev;e->ino=(uint64_t)st->st_ino;e->uid=uid;e->gid=gid;
            __atomic_store_n(&e->seq,s+2,__ATOMIC_RELEASE);
        }
    }
}
static void owner_read(struct stat* st) {owner_read_cached(st,0);}
__attribute__((noinline)) static long owner_write(struct stat* st,unsigned uid,unsigned gid) {
    if(!app_owned(st))return -EPERM;
    char path[1280];owner_path(st,path);
    // Record guest ownership without chowning anything on the host. The
    // metadata directory is created by the owning APK before launching init.
    struct Owner owner={0x504f434b,uid,gid};
    long fd=raw(__NR_openat,AT_FDCWD,(long)path,O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC|O_NOFOLLOW,0600,0,0);
    if(fd<0)return fd;
    long rc=raw(__NR_write,fd,(long)&owner,sizeof(owner),0,0,0);raw(__NR_close,fd,0,0,0,0,0);
    return rc==sizeof(owner)?0:rc<0?rc:-EIO;
}
static long owner_change(struct stat* st,unsigned uid,unsigned gid) {
    struct stat visible=*st;owner_read(&visible);
    if(guest_uid[1] && (visible.st_uid!=guest_uid[1] ||
        (uid!=~0U && uid!=visible.st_uid) || (gid!=~0U && gid!=visible.st_gid)))return -EPERM;
    return owner_write(st,uid==~0U?visible.st_uid:uid,gid==~0U?visible.st_gid:gid);
}
// Android's webview_zygote (UID 1053) holds CAP_SETUID/CAP_SETGID to specialize
// isolated renderer processes (app IDs 99000..99999) with MOUNT_EXTERNAL_NONE.
// App zygotes (app IDs 10000..19999) similarly specialize isolated children in 90000..98999.
static int child_zygote_caller(unsigned caller_uid) {
    if(caller_uid==1053U)return 1;
    unsigned app=caller_uid%100000U;
    return app>=10000U && app<=19999U;
}
static int isolated_child_allowed(unsigned caller_uid,unsigned target_id) {
    unsigned app_id=target_id%100000U;
    if(caller_uid==1053U)return app_id>=99000U && app_id<=99999U;
    unsigned caller_app=caller_uid%100000U;
    if(caller_app>=10000U && caller_app<=19999U && target_id/100000U==caller_uid/100000U)
        return app_id>=90000U && app_id<=98999U;
    return 0;
}
// These are guest credentials only. The kernel UID, capabilities, SELinux
// domain and SO_PEERCRED remain the host application's real credentials.
static long identity_call(long nr,__u64* r) {
    if(nr==__NR_getuid)return guest_uid[0];
    if(nr==__NR_geteuid)return guest_uid[1];
    if(nr==__NR_getgid)return guest_gid[0];
    if(nr==__NR_getegid)return guest_gid[1];
    unsigned* ids=(nr==__NR_getresuid || nr==__NR_setuid || nr==__NR_setreuid || nr==__NR_setresuid)?guest_uid:guest_gid;
    if(nr==__NR_getresuid || nr==__NR_getresgid) {
        for(unsigned i=0;i<3;i++) {long rc=copy_to_user(r[i],(const char*)&ids[i],sizeof(ids[i]));if(rc<0)return rc;}
        return 0;
    }
    if(nr==__NR_setuid || nr==__NR_setgid) {
        unsigned requested=(unsigned)r[0];if(requested==~0U)return -EINVAL;
        int isolated=isolated_child_allowed(guest_uid[1],requested);
        if(guest_uid[1] && !isolated && requested!=ids[0] && requested!=ids[2])return -EPERM;
        if(!guest_uid[1] || isolated)ids[0]=ids[2]=requested;
        ids[1]=requested;return 0;
    }
    unsigned count=(nr==__NR_setreuid || nr==__NR_setregid)?2:3;
    for(unsigned i=0;i<count;i++)if((unsigned)r[i]!=~0U && guest_uid[1]) {
        if(isolated_child_allowed(guest_uid[1],(unsigned)r[i]))continue;
        if(count==2 && i==0) {if((unsigned)r[i]!=ids[0] && (unsigned)r[i]!=ids[1])return -EPERM;}
        else if((unsigned)r[i]!=ids[0] && (unsigned)r[i]!=ids[1] && (unsigned)r[i]!=ids[2])return -EPERM;
    }
    unsigned previous_real=ids[0];
    for(unsigned i=0;i<count;i++)if((unsigned)r[i]!=~0U)ids[i]=(unsigned)r[i];
    if(count==2 && ((unsigned)r[0]!=~0U || ((unsigned)r[1]!=~0U && (unsigned)r[1]!=previous_real)))ids[2]=ids[1];
    return 0;
}
static int identity_number(long nr) {
    return nr==__NR_getuid || nr==__NR_geteuid || nr==__NR_getgid || nr==__NR_getegid ||
        nr==__NR_getresuid || nr==__NR_getresgid || nr==__NR_setuid || nr==__NR_setgid ||
        nr==__NR_setreuid || nr==__NR_setregid || nr==__NR_setresuid || nr==__NR_setresgid;
}
// Private exec transport is consumed by the interpreter before Bionic sees
// environ. It works with an otherwise empty environment and does not need a
// reserved file descriptor that ART could close before exec.
#define STATE_KEY "POCKET_LOADER_STATE_V1="
#define EXEC_KEY "POCKET_LOADER_EXEC_V1="
static char state_hex(unsigned n) {return "0123456789abcdef"[n&15];}
static void identity_encode(char state[STATE_LIMIT]) {
    memcpy(state,STATE_KEY,sizeof(STATE_KEY)-1);size_t at=sizeof(STATE_KEY)-1;
    state[at++]=guest_identity?'1':'0';
    for(unsigned i=0;i<6;i++) {unsigned n=i<3?guest_uid[i]:guest_gid[i-3];
        for(int j=7;j>=0;j--)state[at++]=state_hex(n>>(j*4));}
    state[at++]=state_hex(guest_group_count>>4);state[at++]=state_hex(guest_group_count);
    for(unsigned i=0;i<guest_group_count;i++)for(int j=7;j>=0;j--)state[at++]=state_hex(guest_groups[i]>>(j*4));
    state[at++]=denylist_view?'1':'0';
    if(external_storage_mode)state[at++]=(char)('0'+external_storage_mode);
    state[at]=0;
}
static unsigned hex_value(char c) {return c>='0'&&c<='9'?c-'0':c>='a'&&c<='f'?c-'a'+10:16;}
static void identity_decode(const char* state) {
    const size_t key=sizeof(STATE_KEY)-1;
    size_t size=length(state,STATE_LIMIT);
    if(size<key+51 || !equal(state,STATE_KEY,key))return;
    unsigned count=(hex_value(state[key+49])<<4)|hex_value(state[key+50]);
    size_t expected=key+51+count*8;
    if(count>64 || (size!=expected && size!=expected+1 && size!=expected+2))return;
    if(size>=expected+1 && state[expected]!='0' && state[expected]!='1')return;
    if(size==expected+2 && (state[expected+1]<'0' || state[expected+1]>'4'))return;
    unsigned ids[6];
    for(unsigned i=0;i<6;i++) {unsigned n=0;for(unsigned j=0;j<8;j++) {
        unsigned d=hex_value(state[key+1+i*8+j]);
        if(d==16)return;n=(n<<4)|d;}ids[i]=n;}
    for(unsigned i=0;i<count;i++) {unsigned n=0;for(unsigned j=0;j<8;j++) {
        unsigned d=hex_value(state[key+51+i*8+j]);if(d==16)return;n=(n<<4)|d;}guest_groups[i]=n;}
    guest_group_count=count;
    guest_identity=state[key]=='1';for(unsigned i=0;i<3;i++) {guest_uid[i]=ids[i];guest_gid[i]=ids[i+3];}
    if(size>=expected+1 && state[expected]=='1')denylist_view=1;
    if(size==expected+2)external_storage_mode=(unsigned)(state[expected+1]-'0');
}
static void identity_start(uintptr_t* stack,uintptr_t argc) {
    uintptr_t first=argc+2,end=first;
    while(stack[end])end++;
    for(uintptr_t i=first;i<end;) {
        const char* value=(const char*)stack[i];
        int internal=equal(value,STATE_KEY,sizeof(STATE_KEY)-1);
        if(equal(value,"POCKET_LOADER_BOOT=1",20)) {guest_identity=1;internal=1;}
        if(equal(value,EXEC_KEY,sizeof(EXEC_KEY)-1)) {exec_request=value+sizeof(EXEC_KEY)-1;internal=1;}
        if(internal) {
            if(equal(value,STATE_KEY,sizeof(STATE_KEY)-1))identity_decode(value);
            // Remove the private entry and shift the complete auxv too. No
            // argv strings are moved; pointers in auxv retain their meaning.
            uintptr_t last=end+1;while(stack[last]!=AT_NULL)last+=2;last+=2;
            for(uintptr_t j=i;j+1<last;j++)stack[j]=stack[j+1];end--;
        } else i++;
    }
}
static int elf_header(const Elf64_Ehdr* e) {
    return equal((const char*)e->e_ident,ELFMAG,4) && e->e_ident[EI_CLASS]==ELFCLASS64 &&
        e->e_ident[EI_DATA]==ELFDATA2LSB && e->e_machine==EM_AARCH64 &&
        e->e_phentsize==sizeof(Elf64_Phdr) && e->e_phnum>0 && e->e_phnum<=MAX_PHDR &&
        e->e_phoff<1024*1024;
}
// Prepared ELF executables exec directly (0). Others could make the kernel
// select a host interpreter: unprepared AArch64 ELFs, such as static
// binaries an app ships, run through this loader as the program (1).
// Scripts and AT_EMPTY_PATH fail clearly.
static long prepared_exec(int dir,const char* path) {
    long fd=raw(__NR_openat,dir,(long)path,O_RDONLY|O_CLOEXEC,0,0,0);
    if(fd<0)return fd;
    Elf64_Ehdr e;Elf64_Phdr p;char name[1024];long result=-ENOEXEC;
    if(raw(__NR_pread64,fd,(long)&e,sizeof(e),0,0,0)!=sizeof(e) || !elf_header(&e))goto done;
    if(e.e_type==ET_EXEC || e.e_type==ET_DYN)result=1;
    for(unsigned i=0;i<e.e_phnum;i++) {
        if(raw(__NR_pread64,fd,(long)&p,sizeof(p),e.e_phoff+i*sizeof(p),0,0)!=sizeof(p))break;
        if(p.p_type!=PT_INTERP)continue;
        if(p.p_filesz>sizeof(name) || p.p_filesz<2 || p.p_offset>INT64_MAX)break;
        if(raw(__NR_pread64,fd,(long)name,p.p_filesz,p.p_offset,0,0)!=(long)p.p_filesz)break;
        size_t size=length(pocket_loader_config.interpreter,sizeof(name));
        if(size<p.p_filesz && equal(name,pocket_loader_config.interpreter,size+1))result=0;
        // A shared library names no interpreter; a real dynamic one must
        // be Bionic's, which the loader substitutes with the pinned linker.
        else if(p.p_filesz!=sizeof("/system/bin/linker64") || !equal(name,"/system/bin/linker64",p.p_filesz))result=-ENOEXEC;
        break;
    }
done:raw(__NR_close,fd,0,0,0,0,0);return result;
}
struct KernelAction {void (*handler)(int,siginfo_t*,void*);unsigned long flags;void (*restorer)(void);unsigned long mask;};
static struct KernelAction guest_sigsys;
#ifndef F_ADD_SEALS
#define F_ADD_SEALS 1033
#endif
#ifndef F_GET_SEALS
#define F_GET_SEALS 1034
#endif
#ifndef F_SEAL_WRITE
#define F_SEAL_WRITE 0x0008
#endif
#ifndef F_SEAL_FUTURE_WRITE
#define F_SEAL_FUTURE_WRITE 0x0010
#endif
#ifndef SECCOMP_SET_MODE_FILTER
#define SECCOMP_SET_MODE_FILTER 1
#endif
static void memfd_stat_view(int fd,struct stat* st) {
    // Android untrusted_app SELinux denies fchmod(memfd, 0555), leaving st_mode
    // 0100777 even after ASharedMemory_setProt(PROT_READ) seals F_SEAL_FUTURE_WRITE.
    // Reflect the kernel's actual read-only seal in st_mode so Chromium sees PROT_READ.
    if(fd>=0 && S_ISREG(st->st_mode) && !st->st_nlink && (st->st_mode&0222)) {
        long seals=raw(__NR_fcntl,fd,F_GET_SEALS,0,0,0,0);
        if(seals>0 && (seals&(F_SEAL_WRITE|F_SEAL_FUTURE_WRITE)))st->st_mode&=~(mode_t)0222;
    }
}
static long install_guest_seccomp(long nr,long arg0,long arg1,uintptr_t prog_addr) {
    struct sock_fprog orig;
    long rc=copy_from_user(&orig,prog_addr,sizeof(orig));
    if(rc<0)return rc;
    const unsigned prefix_len=13;
    if(!orig.len || orig.len>4096-prefix_len)return -EINVAL;
    size_t total=(size_t)(orig.len+prefix_len)*sizeof(struct sock_filter);
    int slot=-1;char* buf=scratch_alloc(total,&slot);
    if(!buf)return -ENOMEM;
    struct sock_filter* out=(struct sock_filter*)buf;
    // Allow syscalls originating from pocket-loader itself so guest seccomp filters
    // (e.g. Chromium WebView SandboxedProcessService) never kill loader emulation.
    out[0]=(struct sock_filter)BPF_STMT(BPF_LD|BPF_W|BPF_ABS,offsetof(struct seccomp_data,instruction_pointer)+4);
    out[1]=(struct sock_filter)BPF_JUMP(BPF_JMP|BPF_JEQ|BPF_K,(uint32_t)(LOADER_BASE>>32),0,3);
    out[2]=(struct sock_filter)BPF_STMT(BPF_LD|BPF_W|BPF_ABS,offsetof(struct seccomp_data,instruction_pointer));
    out[3]=(struct sock_filter)BPF_JUMP(BPF_JMP|BPF_JGE|BPF_K,(uint32_t)LOADER_WINDOW,1,0);
    out[4]=(struct sock_filter)BPF_STMT(BPF_RET|BPF_K,SECCOMP_RET_ALLOW);
    // Allow memfd sealing fcntl(F_ADD_SEALS/F_GET_SEALS) used by libcutils ASharedMemory
    // under sys.use_memfd=true (Chromium 95's Android seccomp policy predates memfd seals).
    out[5]=(struct sock_filter)BPF_STMT(BPF_LD|BPF_W|BPF_ABS,offsetof(struct seccomp_data,nr));
    out[6]=(struct sock_filter)BPF_JUMP(BPF_JMP|BPF_JEQ|BPF_K,__NR_fcntl,0,6);
    out[7]=(struct sock_filter)BPF_STMT(BPF_LD|BPF_W|BPF_ABS,offsetof(struct seccomp_data,args[1])+4);
    out[8]=(struct sock_filter)BPF_JUMP(BPF_JMP|BPF_JEQ|BPF_K,0,0,4);
    out[9]=(struct sock_filter)BPF_STMT(BPF_LD|BPF_W|BPF_ABS,offsetof(struct seccomp_data,args[1]));
    out[10]=(struct sock_filter)BPF_JUMP(BPF_JMP|BPF_JEQ|BPF_K,F_ADD_SEALS,1,0);
    out[11]=(struct sock_filter)BPF_JUMP(BPF_JMP|BPF_JEQ|BPF_K,F_GET_SEALS,0,1);
    out[12]=(struct sock_filter)BPF_STMT(BPF_RET|BPF_K,SECCOMP_RET_ALLOW);
    size_t bytes=(size_t)orig.len*sizeof(struct sock_filter);
    rc=0;
    for(size_t off=0;off<bytes;) {
        size_t chunk=bytes-off>PATH_LIMIT?PATH_LIMIT:bytes-off;
        rc=copy_from_user((char*)(out+prefix_len)+off,(uintptr_t)orig.filter+off,chunk);
        if(rc<0)break;
        off+=chunk;
    }
    if(rc>=0) {
        struct sock_fprog wrapped={(unsigned short)(orig.len+prefix_len),out};
        rc=raw(nr,arg0,arg1,(long)&wrapped,0,0,0);
    }
    scratch_free(buf,total,slot);
    return rc;
}
#include "proc_view.h"
#include "firewall_runtime.h"
#include "binder_runtime.h"
__attribute__((noinline)) static void path_dispatch(long,__u64*,ucontext_t*,char*);
#include "ce_runtime.h"
#include "readonly_view.h"
#include "external_runtime.h"
#include "external_kernel_scope.h"
#include "external_namespace_runtime.h"
#include "network_identity_transport.h"
// Filesystem UNIX destinations occur outside bind/connect too. In particular,
// 12L zygote sends SIGCHLD notifications to /data/system/unsolzygotesocket.
// Payload/iovec/control pointers retain their kernel ABI, including SCM_RIGHTS.
static int unix_send_path(long nr,__u64* r) {
    if(nr!=__NR_sendto && nr!=__NR_sendmsg)return 0;
    struct msghdr message;uintptr_t pointer;size_t size;
    if(nr==__NR_sendmsg) {
        long rc=copy_from_user(&message,r[1],sizeof(message));if(rc<0){r[0]=rc;return 1;}
        pointer=(uintptr_t)message.msg_name;size=message.msg_namelen;
    }else {pointer=r[4];size=r[5];}
    if(!pointer || !size || size>sizeof(struct sockaddr_un) || size<sizeof(sa_family_t))return 0;
    struct sockaddr_un address;memset(&address,0,sizeof(address));
    long rc=copy_from_user(&address,pointer,size);if(rc<0){r[0]=rc;return 1;}
    size_t offset=offsetof(struct sockaddr_un,sun_path);
    if(address.sun_family!=AF_UNIX || size<=offset || !address.sun_path[0])return 0;
    if(length(address.sun_path,size-offset)==size-offset){r[0]=(uint64_t)-ENAMETOOLONG;return 1;}
    int slot=-1;char* mapped=scratch_alloc(PATH_LIMIT,&slot);
    if(!mapped){r[0]=(uint64_t)-ENOMEM;return 1;}
    rc=map_path(address.sun_path,mapped);
    size_t count=rc<0?0:length(mapped,PATH_LIMIT);
    if(!rc && count>=sizeof(address.sun_path))rc=-ENAMETOOLONG;
    if(!rc) {
        memcpy(address.sun_path,mapped,count+1);size=offset+count+1;
        if(nr==__NR_sendmsg){message.msg_name=&address;message.msg_namelen=size;rc=raw(nr,r[0],(long)&message,r[2],0,0,0);}
        else rc=raw(nr,r[0],r[1],r[2],r[3],(long)&address,size);
    }
    scratch_free(mapped,PATH_LIMIT,slot);r[0]=rc;return 1;
}
static void path_call(long,__u64*,ucontext_t*);
static void trapped(int signal,siginfo_t* info,void* opaque) {
    ucontext_t* context=opaque;__u64* r=context->uc_mcontext.regs;
    if(info->si_code!=SYS_SECCOMP || info->si_errno!=FILTER_MARKER || info->si_arch!=AUDIT_ARCH_AARCH64) {
        struct KernelAction act=guest_sigsys;
        uintptr_t fn=(uintptr_t)act.handler;
        if(fn==(uintptr_t)SIG_IGN)return;
        if(fn && fn!=(uintptr_t)SIG_DFL) {
            if(act.flags&SA_RESETHAND)memset(&guest_sigsys,0,sizeof(guest_sigsys));
            unsigned long old_mask=0;
            if(act.mask) {
                unsigned long add=act.mask&~(1UL<<(SIGSYS-1));
                raw(__NR_rt_sigprocmask,SIG_BLOCK,(long)&add,(long)&old_mask,8,0,0);
            }
            if(act.flags&SA_SIGINFO)act.handler(signal,info,opaque);
            else ((void(*)(int))fn)(signal);
            if(act.mask)raw(__NR_rt_sigprocmask,SIG_SETMASK,(long)&old_mask,0,8,0,0);
            return;
        }
        fail("unexpected SIGSYS",info->si_syscall);
    }
    long nr=info->si_syscall;
    if(readonly_fd_dispatch(nr,r))return;
    if(ce_fd_dispatch(nr,r))return;
    if(proc_fd_dispatch(nr,r))return;
    if(external_directory_fd_dispatch(nr,r))return;
    if(external_namespace_fd_dispatch(nr,r))return;
    // These are additionally trapped only for the directory VFS. Every other
    // FD retains the kernel fast path instead of entering pathname mapping.
    if(nr==__NR_read || nr==__NR_readv || nr==__NR_pread64 || nr==__NR_preadv || nr==__NR_preadv2 || nr==__NR_lseek ||
       nr==__NR_getsockopt || nr==__NR_setsockopt || nr==__NR_listen || nr==__NR_accept || nr==__NR_accept4 ||
       nr==__NR_shutdown || nr==__NR_recvfrom || nr==__NR_recvmsg || nr==__NR_recvmmsg) {
        r[0]=raw(nr,r[0],r[1],r[2],r[3],r[4],r[5]);return;
    }
    if(nr==__NR_pwrite64 || nr==__NR_pwritev || nr==__NR_pwritev2 || nr==__NR_ftruncate) {
        r[0]=raw(nr,r[0],r[1],r[2],r[3],r[4],r[5]);return;
    }
    if(nr==__NR_mmap) {
        char source[64];struct stat st;
        if(!(r[3]&MAP_ANONYMOUS) && proc_fd_info((int)r[4],source,&st))r[0]=(uint64_t)-ENODEV;
        else if(!(r[3]&MAP_ANONYMOUS) && (r[2]&PROT_WRITE) && (r[3]&MAP_PRIVATE) && (int)r[4]>=0) {
            // AOSP 12L WebView 95 probes memfd protection with
            // mmap(NULL, page_size, PROT_READ|PROT_WRITE, MAP_PRIVATE, fd, 0),
            // expecting ashmem's -EPERM; F_SEAL_FUTURE_WRITE only blocks MAP_SHARED.
            long seals=raw(__NR_fcntl,r[4],F_GET_SEALS,0,0,0,0);
            if(seals>0 && (seals&F_SEAL_FUTURE_WRITE))r[0]=(uint64_t)-EPERM;
            else r[0]=raw(nr,r[0],r[1],r[2],r[3],r[4],r[5]);
        }
        else r[0]=raw(nr,r[0],r[1],r[2],r[3],r[4],r[5]);
        return;
    }
    if(unix_send_path(nr,r))return;
    if(firewall_dispatch(nr,r))return;
    if(binder_dispatch(nr,r))return;
    if(external_statfs_dispatch(nr,r))return;
    if(nr==__NR_getdents64 && denylist_view){r[0]=denylist_getdents((int)r[0],r[1],r[2]);return;}
    if(nr==__NR_fchmod) {
        long rc=raw(nr,r[0],r[1],0,0,0,0);
        if((rc==-EACCES || rc==-EPERM) && raw(__NR_fcntl,r[0],F_GET_SEALS,0,0,0,0)>=0)rc=0;
        r[0]=rc;return;
    }
    if(nr==__NR_fchdir || nr==__NR_ioctl || nr==__NR_close || nr==__NR_dup || nr==__NR_dup3 || nr==__NR_fcntl || nr==__NR_flock ||
       nr==__NR_getdents64 || nr==__NR_fsync || nr==__NR_fdatasync || nr==__NR_fstatfs ||
       nr==__NR_fgetxattr || nr==__NR_fsetxattr || nr==__NR_flistxattr || nr==__NR_fremovexattr){
        r[0]=raw(nr,r[0],r[1],r[2],r[3],r[4],r[5]);return;
    }
    if(nr==__NR_getpid) {
        if(r[0]==PROBE_INPUT) {r[0]=PROBE_OUTPUT;return;}
        if(r[0]==CONTROL_INPUT) {
            if(r[1]==8){r[0]=external_kernel_scope((unsigned)r[2]);return;}
            if(r[1]==7){r[0]=external_storage_mode;return;}
            if(r[1]==6){
                if(!guest_identity) {r[0]=(uint64_t)-EPERM;return;}
                if(guest_uid[1] && !(r[2]==0 && child_zygote_caller(guest_uid[1]))) {r[0]=(uint64_t)-EPERM;return;}
                if(r[2]>4){r[0]=(uint64_t)-EINVAL;return;}
                external_storage_mode=(unsigned)r[2];r[0]=0;return;
            }
            if(r[1]==5){r[0]=ce_vendor_enabled?0x504c3202UL:0;return;}
            if(r[1]==4){r[0]=denylist_view;return;}
            if(r[1]==3){
                if(!guest_identity || guest_uid[1]){r[0]=(uint64_t)-EPERM;return;}
                denylist_view=1;module_view=0;r[0]=0;return;
            }
            if(guest_identity && r[1]==2){r[0]=binder_host_scope((unsigned)r[2]);return;}
            if(!guest_identity || r[1]!=1) {r[0]=(uint64_t)-ENOSYS;return;}
            if(r[2]>64) {r[0]=(uint64_t)-EINVAL;return;}
            unsigned groups[64];long rc=r[2]?copy_from_user(groups,r[3],r[2]*sizeof(unsigned)):0;
            if(!rc && guest_uid[1]) {
                if(!child_zygote_caller(guest_uid[1]))rc=-EPERM;
                else for(unsigned i=0;i<r[2];i++)if(!isolated_child_allowed(guest_uid[1],groups[i])){rc=-EPERM;break;}
            }
            if(!rc) {guest_group_count=(unsigned)r[2];if(r[2])memcpy(guest_groups,groups,r[2]*sizeof(unsigned));}
            r[0]=rc;return;
        }
        r[0]=raw(nr,0,0,0,0,0,0);return;
    }
    if(nr==__NR_getgroups && guest_identity) {
        if(!r[0]) {r[0]=guest_group_count;return;}
        if((long)r[0]<0 || r[0]<guest_group_count) {r[0]=(uint64_t)-EINVAL;return;}
        long rc=copy_to_user(r[1],(const char*)guest_groups,guest_group_count*sizeof(unsigned));
        r[0]=rc<0?rc:guest_group_count;return;
    }
    if(nr==__NR_getgroups) {r[0]=raw(nr,r[0],r[1],0,0,0,0);return;}
    if(nr==__NR_settimeofday) {r[0]=(uint64_t)-EPERM;return;}
    if(nr==__NR_timerfd_create) {
        long clock=r[0];if(clock==8)clock=0;if(clock==9)clock=7;
        r[0]=raw(nr,clock,r[1],0,0,0,0);return;
    }
    if(nr==__NR_rt_sigprocmask) {
        if(r[3]!=8) {r[0]=(uint64_t)-EINVAL;return;}
        unsigned long mask,previous=*(unsigned long*)&context->uc_sigmask;
        if(r[1]) {
            long rc=copy_from_user(&mask,r[1],sizeof(mask));if(rc<0) {r[0]=rc;return;}
            if(r[0]!=SIG_BLOCK && r[0]!=SIG_UNBLOCK && r[0]!=SIG_SETMASK) {r[0]=(uint64_t)-EINVAL;return;}
        }
        if(r[2]) {long rc=copy_to_user(r[2],(const char*)&previous,sizeof(previous));if(rc<0) {r[0]=rc;return;}}
        if(r[1]) {
            unsigned long next=r[0]==SIG_BLOCK?previous|mask:r[0]==SIG_UNBLOCK?previous&~mask:mask;
            next&=~(1UL<<(SIGSYS-1));*(unsigned long*)&context->uc_sigmask=next;
        }
        r[0]=0;return;
    }
    if(nr==__NR_prctl) {
        if(r[0]==PR_SET_SECCOMP && r[1]==SECCOMP_MODE_FILTER)
            r[0]=install_guest_seccomp(nr,r[0],r[1],r[2]);
        else r[0]=raw(nr,r[0],r[1],r[2],r[3],r[4],r[5]);
        return;
    }
    if(nr==__NR_seccomp) {
        if(r[0]==SECCOMP_SET_MODE_FILTER)
            r[0]=install_guest_seccomp(nr,r[0],r[1],r[2]);
        else r[0]=raw(nr,r[0],r[1],r[2],r[3],r[4],r[5]);
        return;
    }
    if(nr==__NR_rt_sigaction) {
        if(r[0]==SIGSYS) {
            if(r[3]!=8) {r[0]=(uint64_t)-EINVAL;return;}
            struct KernelAction previous=guest_sigsys,next;
            if(r[1]) {
                long rc=copy_from_user(&next,r[1],sizeof(next));if(rc<0) {r[0]=rc;return;}
            }
            if(r[2]) {
                long rc=copy_to_user(r[2],(const char*)&previous,sizeof(previous));if(rc<0) {r[0]=rc;return;}
            }
            if(r[1])guest_sigsys=next;
            r[0]=0;return;
        }
        struct KernelAction action;long address=r[1];
        if(address) {
            long rc=copy_from_user(&action,address,sizeof(action));if(rc<0) {r[0]=rc;return;}
            action.mask&=~(1UL<<(SIGSYS-1));
            address=(long)&action;
        }
        r[0]=raw(nr,r[0],address,r[2],r[3],r[4],r[5]);return;
    }
    if(identity_number(nr)) {
        r[0]=guest_identity?(uint64_t)identity_call(nr,r):(uint64_t)raw(nr,r[0],r[1],r[2],r[3],r[4],r[5]);
        if(guest_identity && !r[0] && (nr==__NR_setuid || nr==__NR_setresuid || nr==__NR_setreuid ||
            nr==__NR_setgid || nr==__NR_setresgid || nr==__NR_setregid))binder_publish_identity();
        return;
    }
    if(nr==__NR_getcwd) {
        int slot=-1;char* cwd=scratch_alloc(PATH_LIMIT,&slot);
        if(!cwd) {r[0]=(uint64_t)-ENOMEM;return;}
        long rc=raw(nr,(long)cwd,PATH_LIMIT,0,0,0,0);
        if(rc>0) {const char* value=external_lower_view(cwd,external_namespace_enabled);
            if(!value)value=visible_path(cwd);size_t size=length(value,PATH_LIMIT)+1;
            rc=size>r[1]?-ERANGE:copy_to_user(r[0],value,size);}
        scratch_free(cwd,PATH_LIMIT,slot);r[0]=rc;return;
    }
    if(nr==__NR_bind || nr==__NR_connect) {
        if(nr==__NR_connect) {
            long rc=firewall_address((int)r[0],r[1],r[2]);
            if(rc<0) {r[0]=rc;return;}
        }
        // Abstract UNIX addresses and IP sockets retain their kernel ABI.
        struct sockaddr_un address;long rc;
        if(r[2]>sizeof(address) || r[2]<sizeof(address.sun_family)) {
            r[0]=raw(nr,r[0],r[1],r[2],0,0,0);return;
        }
        memset(&address,0,sizeof(address));rc=copy_from_user(&address,r[1],r[2]);
        if(rc<0) {r[0]=rc;return;}
        if(address.sun_family==AF_UNIX && r[2]>offsetof(struct sockaddr_un,sun_path) && address.sun_path[0]) {
            size_t size=r[2]-offsetof(struct sockaddr_un,sun_path);
            if(length(address.sun_path,size)==size) {r[0]=(uint64_t)-ENAMETOOLONG;return;}
            int slot=-1;char* mapped=scratch_alloc(PATH_LIMIT,&slot);
            if(!mapped) {r[0]=(uint64_t)-ENOMEM;return;}
            rc=map_path(address.sun_path,mapped);
            size_t n=rc<0?0:length(mapped,PATH_LIMIT);
            if(!rc && n>=sizeof(address.sun_path))rc=-ENAMETOOLONG;
            if(!rc) {
                int send_identity=nr==__NR_connect && network_identity_enabled &&
                    (equal(address.sun_path,"/dev/socket/dnsproxyd",sizeof("/dev/socket/dnsproxyd")) ||
                     equal(address.sun_path,"/dev/socket/fwmarkd",sizeof("/dev/socket/fwmarkd")));
                memcpy(address.sun_path,mapped,n+1);
                rc=raw(nr,r[0],(long)&address,offsetof(struct sockaddr_un,sun_path)+n+1,0,0,0);
                if(!rc && send_identity) {
                    rc=pocket_network_send_identity((int)r[0]);
                    if(rc<0)raw(__NR_shutdown,r[0],SHUT_RDWR,0,0,0,0);
                }
            }
            scratch_free(mapped,PATH_LIMIT,slot);r[0]=rc;return;
        }
        r[0]=raw(nr,r[0],r[1],r[2],0,0,0);return;
    }
    if(nr==__NR_getsockname || nr==__NR_getpeername) {
        struct sockaddr_un address;unsigned capacity=0,size=sizeof(address);
        long rc=copy_from_user(&capacity,r[2],sizeof(capacity));
        if(rc<0) {r[0]=rc;return;}
        rc=raw(nr,r[0],(long)&address,(long)&size,0,0,0);
        if(!rc && address.sun_family==AF_UNIX && size<=sizeof(address) && address.sun_path[0]) {
            address.sun_path[sizeof(address.sun_path)-1]=0;
            const char* visible=visible_path(address.sun_path);
            size_t n=length(visible,sizeof(address.sun_path));
            for(size_t i=0;i<=n;i++)address.sun_path[i]=visible[i];
            size=offsetof(struct sockaddr_un,sun_path)+n+1;
        }
        if(!rc) {unsigned count=capacity<size?capacity:size;
            if(count>sizeof(address))count=sizeof(address);
            rc=copy_to_user(r[1],(const char*)&address,count);
            if(rc>=0)rc=copy_to_user(r[2],(const char*)&size,sizeof(size));if(rc>=0)rc=0;}
        r[0]=rc;return;
    }
    if(nr==__NR_fchown && !guest_identity) {r[0]=raw(nr,r[0],r[1],r[2],0,0,0);return;}
    if(nr==__NR_fchown && guest_identity) {
        struct stat st;long rc=raw(__NR_fstat,r[0],(long)&st,0,0,0,0);
        r[0]=rc<0?rc:owner_change(&st,r[1],r[2]);return;
    }
    if(nr==__NR_fstat) {
        // Let the kernel validate & write user buffer r[1] directly; if it
        // succeeds, r[1] is proven mapped and writable so no pipe copy is needed.
        long rc=raw(nr,r[0],r[1],0,0,0,0);
        if(!rc) {
            struct stat st,orig;
            memcpy(&st,(const void*)(uintptr_t)r[1],sizeof(st));
            orig=st;
            proc_stat_view((int)r[0],&st);
            memfd_stat_view((int)r[0],&st);
            owner_read(&st);
            if(!equal((const char*)&st,(const char*)&orig,sizeof(st)))
                memcpy((void*)(uintptr_t)r[1],&st,sizeof(st));
        }
        r[0]=rc;return;
    }
    path_call(nr,r,context);
}
__attribute__((noinline)) static void path_dispatch(long nr,__u64* r,ucontext_t* context,char* scratch);
__attribute__((noinline)) static void path_call(long nr,__u64* r,ucontext_t* context) {
    const size_t size=8*PATH_LIMIT;
    int slot=-1;char* memory=scratch_alloc(size,&slot);
    if(!memory) {r[0]=(uint64_t)-ENOMEM;return;}
    path_dispatch(nr,r,context,memory);
    scratch_free(memory,size,slot);
}
__attribute__((noinline)) static void path_dispatch(long nr,__u64* r,ucontext_t* context,char* scratch) {
    if(nr==__NR_utimensat && !r[1]) {
        if(readonly_view && readonly_fd((int)r[0],scratch))r[0]=(uint64_t)-EROFS;
        else r[0]=raw(nr,r[0],r[1],r[2],r[3],r[4],r[5]);return;
    }
    unsigned argument=nr==__NR_symlinkat?2:(nr==__NR_execve || nr==__NR_chdir || nr==__NR_truncate || nr==__NR_statfs ||
        nr==__NR_getxattr || nr==__NR_lgetxattr || nr==__NR_setxattr || nr==__NR_lsetxattr ||
        nr==__NR_listxattr || nr==__NR_llistxattr || nr==__NR_removexattr || nr==__NR_lremovexattr)?0:1;
    char* original=scratch;char* mapped=scratch+PATH_LIMIT;
    // Long-lived init execs services after Magisk publishes the view.
    if(nr==__NR_execve || nr==__NR_execveat)module_view_check();
    unsigned parentProbe=0;
    long status=(nr==__NR_newfstatat && (r[3]&AT_EMPTY_PATH) && !r[1])?(original[0]=0,0):copy_path(original,r[argument]);
    if(status>=0 && ce_path_dispatch(nr,r,context,original,status))return;
    if(status>=0)status=denylist_view?denylist_at(argument?(int)r[argument-1]:AT_FDCWD,original,mapped,scratch+3*PATH_LIMIT):map_path_parent_probe(original,mapped,external_namespace_enabled,&parentProbe);
    if(status<0) {r[0]=status;return;}
    if(denylist_view && denylist_resolved(argument?(int)r[argument-1]:AT_FDCWD,mapped,scratch+3*PATH_LIMIT)){r[0]=(uint64_t)-ENOENT;return;}
#ifdef POCKET_LOADER_DIAGNOSTICS
    raw(__NR_write,2,(long)"LOADER_PATH ",12,0,0,0);
    raw(__NR_write,2,(long)original,length(original,PATH_LIMIT),0,0,0);
    raw(__NR_write,2,(long)" -> ",4,0,0,0);
    raw(__NR_write,2,(long)mapped,length(mapped,PATH_LIMIT),0,0,0);
    raw(__NR_write,2,(long)"\n",1,0,0,0);
#endif
    long a[6];for(unsigned i=0;i<6;i++)a[i]=r[i];a[argument]=(long)mapped;
    char* second=scratch+2*PATH_LIMIT;
    if(nr==__NR_renameat || nr==__NR_renameat2 || nr==__NR_linkat) {
        char* path=scratch+3*PATH_LIMIT;status=copy_path(path,r[3]);if(status>=0)status=denylist_view?denylist_at((int)r[2],path,second,scratch+5*PATH_LIMIT):map_path_parent_probe(path,second,external_namespace_enabled,&parentProbe);
        if(status<0) {r[0]=status;return;}a[3]=(long)second;
    }
    if(nr==__NR_symlinkat) {
        // Relative targets remain relative; absolute targets point into this
        // instance. readlink reverses the physical prefix for guest callers.
        char* target=scratch+3*PATH_LIMIT;status=copy_path(target,r[0]);
        if(status>=0)status=map_path(target,second);
        if(status<0) {r[0]=status;return;}
        a[0]=(long)second;
    }
    if(readonly_view) {
        status=readonly_path_check(nr,a,scratch+3*PATH_LIMIT);
        if(status<0){r[0]=status;return;}
    }
    if(external_namespace_path_dispatch(nr,r,original,mapped,second,scratch+3*PATH_LIMIT))return;
    if(external_open_dispatch(nr,r,original,mapped,scratch+3*PATH_LIMIT))return;
    if(parentProbe){r[0]=(uint64_t)-EPERM;return;}
    if(nr==__NR_fchownat && guest_identity) {
        if(a[4] & ~(AT_SYMLINK_NOFOLLOW|AT_EMPTY_PATH)) {r[0]=(uint64_t)-EINVAL;return;}
        struct stat st;status=raw(__NR_newfstatat,a[0],a[1],(long)&st,a[4],0,0);
        r[0]=status<0?status:owner_change(&st,r[2],r[3]);return;
    }
    if(nr==__NR_newfstatat) {
        status=raw(nr,a[0],a[1],r[2],a[3],0,0);
        if(!status) {
            struct stat st,orig;
            memcpy(&st,(const void*)(uintptr_t)r[2],sizeof(st));
            orig=st;
            if(!(a[3]&AT_SYMLINK_NOFOLLOW) && S_ISREG(st.st_mode) && !st.st_nlink) {
                if(!mapped[0] && (a[3]&AT_EMPTY_PATH)) {proc_stat_view((int)a[0],&st);memfd_stat_view((int)a[0],&st);}
                else {
                    long fd=raw(__NR_openat,a[0],a[1],O_PATH|O_CLOEXEC,0,0,0);
                    if(fd>=0) {proc_stat_view((int)fd,&st);memfd_stat_view((int)fd,&st);raw(__NR_close,fd,0,0,0,0,0);}
                }
            }
            // Magisk's preinit partition: setup.sh backs it with a persistent
            // directory and leaves this regular file as its node, since the app
            // cannot create block devices. The node reports its backing filesystem.
            if(S_ISREG(st.st_mode) && equal(original,PREINIT_NODE,sizeof(PREINIT_NODE))) {
                st.st_mode=S_IFBLK|(st.st_mode&07777);st.st_rdev=st.st_dev;st.st_size=0;
            }
            owner_read_cached(&st,readonly_view && readonly_physical(mapped));
            if(!equal((const char*)&st,(const char*)&orig,sizeof(st)))
                memcpy((void*)(uintptr_t)r[2],&st,sizeof(st));
        }
        r[0]=status;return;
    }
    if(nr==__NR_readlinkat) {
        if(!r[3] || r[3]>INT32_MAX) {r[0]=(uint64_t)-EINVAL;return;}
        char* value=scratch+3*PATH_LIMIT;status=raw(nr,a[0],a[1],(long)value,PATH_LIMIT,0,0);
        if(status<0) {r[0]=status;return;}
        const char* visible=value;size_t size=(size_t)status;
        char source[64];struct stat original_stat;
        if(size<PATH_LIMIT) {
            value[size]=0;
            if(proc_decode_link(value,source,&original_stat)) {size=length(source,sizeof(source));memcpy(value,source,size+1);}
            // A loader-run program sees its own executable, not this loader.
            else if(exec_target[0] && equal(value,pocket_loader_config.interpreter,size+1)) {
                size=length(exec_target,PATH_LIMIT);memcpy(value,exec_target,size+1);
            }
        }
        if(size<PATH_LIMIT) {value[size]=0;visible=visible_path(value);size=length(visible,PATH_LIMIT);}
        if(size>r[3])size=r[3];
        r[0]=copy_to_user(r[2],visible,size);return;
    }
    if(nr==__NR_execve || nr==__NR_execveat) {
        if(nr==__NR_execveat && a[4]) {r[0]=(uint64_t)-EOPNOTSUPP;return;}
        // Busybox and Magisk re-exec themselves by this name.
        if(exec_target[0] && equal(mapped,"/proc/self/exe",15) && (nr==__NR_execve || a[0]==AT_FDCWD))
            memcpy(mapped,exec_target,length(exec_target,PATH_LIMIT)+1);
        status=prepared_exec(nr==__NR_execve?AT_FDCWD:(int)a[0],mapped);
        if(status<0) {r[0]=status;return;}
        char* request=scratch+6*PATH_LIMIT;
        if(status) {
            // The kernel loads this loader as a static program; it maps the
            // target with the same handler and identity transport.
            size_t key=sizeof(EXEC_KEY)-1,n=length(mapped,PATH_LIMIT),at=key;
            if(mapped[0]!='/') {
                if(nr==__NR_execveat && a[0]!=AT_FDCWD) {r[0]=(uint64_t)-ENOEXEC;return;}
                status=raw(__NR_getcwd,(long)request+key,PATH_LIMIT-key,0,0,0,0);
                if(status<0) {r[0]=status;return;}
                at=key+length(request+key,PATH_LIMIT-key);request[at++]='/';
            }
            if(at+n>=PATH_LIMIT) {r[0]=(uint64_t)-ENAMETOOLONG;return;}
            memcpy(request,EXEC_KEY,key);memcpy(request+at,mapped,n+1);
            a[nr==__NR_execve?0:1]=(long)pocket_loader_config.interpreter;
        } else request=0;
        // Exec preserves signal masks. Restore the pre-trap mask before losing
        // this signal frame, so SIGSYS remains usable in the next interpreter.
        char* state=scratch+7*PATH_LIMIT;identity_encode(state);
        uintptr_t* env=(uintptr_t*)(scratch+4*PATH_LIMIT);unsigned count=0;uintptr_t source=nr==__NR_execve?r[2]:r[3];
        if(source)for(;count<1022;count++) {
            status=copy_from_user(env+count,source+count*sizeof(uintptr_t),sizeof(uintptr_t));
            if(status<0) {r[0]=status;return;}if(!env[count])break;
        }
        if(count==1022) {r[0]=(uint64_t)-E2BIG;return;}
        env[count++]=(uintptr_t)state;if(request)env[count++]=(uintptr_t)request;env[count]=0;a[nr==__NR_execve?2:3]=(long)env;
        status=raw(__NR_rt_sigprocmask,SIG_SETMASK,(long)&context->uc_sigmask,0,8,0,0);
        if(status<0) {r[0]=status;return;}
        proc_prepare_exec();
        r[0]=raw(nr,a[0],a[1],a[2],a[3],a[4],a[5]);return;
    }
    int created=0;struct stat old;
    if(guest_identity && (nr==__NR_mkdirat || (nr==__NR_openat && (a[2]&O_CREAT))))
        created=raw(__NR_newfstatat,a[0],a[1],(long)&old,AT_SYMLINK_NOFOLLOW,0,0)==-ENOENT;
    long result=raw(nr,a[0],a[1],a[2],a[3],a[4],a[5]);
    if(nr==__NR_openat && result<0)result=proc_reopen_at((int)a[0],mapped,(int)a[2],result);
    if(nr==__NR_openat && result>=0)result=proc_open_view((int)result,(int)a[2]);
    if(result>=0 && created) {
        struct stat st;long rc=nr==__NR_openat?raw(__NR_fstat,result,(long)&st,0,0,0,0):
            raw(__NR_newfstatat,a[0],a[1],(long)&st,AT_SYMLINK_NOFOLLOW,0,0);
        if(!rc)rc=owner_write(&st,guest_uid[1],guest_gid[1]);
        if(rc<0) {if(nr==__NR_openat)raw(__NR_close,result,0,0,0,0,0);result=rc;}
    }
    r[0]=result;
}
static void install_handler(void) {
    // Application handlers (notably zygote's SIGCHLD handler) can interrupt a
    // blocking syscall below and perform intercepted I/O themselves. Leaving
    // SIGSYS auto-blocked would make that nested seccomp trap fatal.
    struct KernelAction action={trapped,SA_SIGINFO|SA_NODEFER|0x04000000UL,pocket_restore_rt,0};
    long result=raw(__NR_rt_sigaction,SIGSYS,(long)&action,0,8,0,0);
    if(result<0)fail("sigaction",result);
}
#include "mmap_filter.h"
static void install_filter(void) {
    struct sock_filter code[384];unsigned used=0;
#define STMT(c,k) do {code[used++]=(struct sock_filter)BPF_STMT(c,k);}while(0)
#define JUMP(c,k,t,f) do {code[used++]=(struct sock_filter)BPF_JUMP(c,k,t,f);}while(0)
    STMT(BPF_LD|BPF_W|BPF_ABS,offsetof(struct seccomp_data,arch));
    JUMP(BPF_JMP|BPF_JEQ|BPF_K,AUDIT_ARCH_AARCH64,1,0);
    STMT(BPF_RET|BPF_K,SECCOMP_RET_KILL);
    STMT(BPF_LD|BPF_W|BPF_ABS,offsetof(struct seccomp_data,instruction_pointer)+4);
    JUMP(BPF_JMP|BPF_JEQ|BPF_K,LOADER_BASE>>32,0,3);
    STMT(BPF_LD|BPF_W|BPF_ABS,offsetof(struct seccomp_data,instruction_pointer));
    JUMP(BPF_JMP|BPF_JGE|BPF_K,LOADER_WINDOW,1,0);
    STMT(BPF_RET|BPF_K,SECCOMP_RET_ALLOW);
    STMT(BPF_LD|BPF_W|BPF_ABS,offsetof(struct seccomp_data,nr));
    // Hot-path BPF filters first when external_namespace_enabled and
    // external_files_enabled are off: allow read/write on fds < PROC_FD_BASE,
    // non-Binder ioctls, and F_GETFD / low-fd F_GETFL directly in the kernel.
    if(!external_namespace_enabled && !external_files_enabled) {
        const unsigned proc_rw[]={__NR_read,__NR_write,__NR_pread64,__NR_readv,__NR_writev,
            __NR_pwrite64,__NR_preadv,__NR_preadv2,__NR_pwritev,__NR_pwritev2};
        const unsigned count=sizeof(proc_rw)/sizeof(proc_rw[0]);
        for(unsigned i=0;i+1<count;i++)JUMP(BPF_JMP|BPF_JEQ|BPF_K,proc_rw[i],(unsigned char)(count-1-i),0);
        JUMP(BPF_JMP|BPF_JEQ|BPF_K,proc_rw[count-1],0,6);
        STMT(BPF_LD|BPF_W|BPF_ABS,offsetof(struct seccomp_data,args[0])+4);
        JUMP(BPF_JMP|BPF_JEQ|BPF_K,0,0,2);
        STMT(BPF_LD|BPF_W|BPF_ABS,offsetof(struct seccomp_data,args[0]));
        JUMP(BPF_JMP|BPF_JGE|BPF_K,PROC_FD_BASE,0,1);
        STMT(BPF_RET|BPF_K,SECCOMP_RET_TRAP|FILTER_MARKER);
        STMT(BPF_RET|BPF_K,SECCOMP_RET_ALLOW);

        JUMP(BPF_JMP|BPF_JEQ|BPF_K,__NR_ioctl,0,4);
        STMT(BPF_LD|BPF_W|BPF_ABS,offsetof(struct seccomp_data,args[1]));
        JUMP(BPF_JMP|BPF_JEQ|BPF_K,(uint32_t)BINDER_WRITE_READ,0,1);
        STMT(BPF_RET|BPF_K,SECCOMP_RET_TRAP|FILTER_MARKER);
        STMT(BPF_RET|BPF_K,SECCOMP_RET_ALLOW);

        JUMP(BPF_JMP|BPF_JEQ|BPF_K,__NR_fcntl,0,11);
        STMT(BPF_LD|BPF_W|BPF_ABS,offsetof(struct seccomp_data,args[1])+4);
        JUMP(BPF_JMP|BPF_JEQ|BPF_K,0,0,7);
        STMT(BPF_LD|BPF_W|BPF_ABS,offsetof(struct seccomp_data,args[1]));
        JUMP(BPF_JMP|BPF_JEQ|BPF_K,F_GETFD,6,0);
        JUMP(BPF_JMP|BPF_JEQ|BPF_K,F_GETFL,0,4);
        STMT(BPF_LD|BPF_W|BPF_ABS,offsetof(struct seccomp_data,args[0])+4);
        JUMP(BPF_JMP|BPF_JEQ|BPF_K,0,0,2);
        STMT(BPF_LD|BPF_W|BPF_ABS,offsetof(struct seccomp_data,args[0]));
        JUMP(BPF_JMP|BPF_JGE|BPF_K,PROC_FD_BASE,0,1);
        STMT(BPF_RET|BPF_K,SECCOMP_RET_TRAP|FILTER_MARKER);
        STMT(BPF_RET|BPF_K,SECCOMP_RET_ALLOW);
    }
    for(unsigned i=0;i<sizeof(pocket_mmap_filter)/sizeof(*pocket_mmap_filter);i++)
        code[used++]=pocket_mmap_filter[i];
    // An opt-in getpid argument distinguishes our filter from host filters.
    JUMP(BPF_JMP|BPF_JEQ|BPF_K,__NR_getpid,0,5);
    STMT(BPF_LD|BPF_W|BPF_ABS,offsetof(struct seccomp_data,args));
    JUMP(BPF_JMP|BPF_JEQ|BPF_K,PROBE_INPUT,2,0);
    JUMP(BPF_JMP|BPF_JEQ|BPF_K,CONTROL_INPUT,1,0);
    STMT(BPF_RET|BPF_K,SECCOMP_RET_ALLOW);
    STMT(BPF_RET|BPF_K,SECCOMP_RET_TRAP|FILTER_MARKER);
    // INTERNET permission gates IP socket creation. Other socket families
    // retain their existing fast path, including private UNIX IPC.
    JUMP(BPF_JMP|BPF_JEQ|BPF_K,__NR_socket,0,5);
    STMT(BPF_LD|BPF_W|BPF_ABS,offsetof(struct seccomp_data,args));
    JUMP(BPF_JMP|BPF_JEQ|BPF_K,AF_INET,2,0);
    JUMP(BPF_JMP|BPF_JEQ|BPF_K,AF_INET6,1,0);
    STMT(BPF_RET|BPF_K,SECCOMP_RET_ALLOW);
    STMT(BPF_RET|BPF_K,SECCOMP_RET_TRAP|FILTER_MARKER);
    // Trap prctl(PR_SET_SECCOMP, ...) so guest seccomp filters allow loader syscalls.
    JUMP(BPF_JMP|BPF_JEQ|BPF_K,__NR_prctl,0,6);
    STMT(BPF_LD|BPF_W|BPF_ABS,offsetof(struct seccomp_data,args[0])+4);
    JUMP(BPF_JMP|BPF_JEQ|BPF_K,0,0,2);
    STMT(BPF_LD|BPF_W|BPF_ABS,offsetof(struct seccomp_data,args[0]));
    JUMP(BPF_JMP|BPF_JEQ|BPF_K,PR_SET_SECCOMP,1,0);
    STMT(BPF_RET|BPF_K,SECCOMP_RET_ALLOW);
    STMT(BPF_RET|BPF_K,SECCOMP_RET_TRAP|FILTER_MARKER);
    const unsigned numbers[]={__NR_close,__NR_dup,__NR_dup3,__NR_flock,__NR_seccomp,__NR_openat,__NR_newfstatat,__NR_faccessat,__NR_readlinkat,
        __NR_getdents64,__NR_fchmod,__NR_fsync,__NR_fdatasync,
        __NR_fstatfs,__NR_fgetxattr,__NR_fsetxattr,__NR_flistxattr,__NR_fremovexattr,
        __NR_sendto,__NR_sendmsg,__NR_sendmmsg,__NR_ftruncate,__NR_sendfile,__NR_splice,__NR_copy_file_range,
        __NR_execve,__NR_execveat,__NR_rt_sigaction,__NR_rt_sigprocmask,__NR_getcwd,__NR_chdir,__NR_fchdir,
        __NR_mkdirat,__NR_unlinkat,__NR_renameat,__NR_renameat2,__NR_linkat,__NR_symlinkat,
        __NR_fchmodat,__NR_fchownat,__NR_utimensat,__NR_truncate,__NR_mknodat,
        __NR_statfs,__NR_inotify_add_watch,__NR_getxattr,__NR_lgetxattr,__NR_setxattr,__NR_lsetxattr,
        __NR_listxattr,__NR_llistxattr,__NR_removexattr,__NR_lremovexattr,__NR_getgroups,
        __NR_timerfd_create,__NR_settimeofday,__NR_bind,__NR_connect,__NR_getsockname,__NR_getpeername,__NR_fstat,__NR_fchown,
        __NR_getuid,__NR_geteuid,__NR_getgid,__NR_getegid,__NR_getresuid,__NR_getresgid,
        __NR_setuid,__NR_setgid,__NR_setreuid,__NR_setregid,__NR_setresuid,__NR_setresgid};
    for(unsigned i=0;i<sizeof(numbers)/sizeof(numbers[0]);i++) {
        JUMP(BPF_JMP|BPF_JEQ|BPF_K,numbers[i],0,1);
        STMT(BPF_RET|BPF_K,SECCOMP_RET_TRAP|FILTER_MARKER);
    }
    if(external_namespace_enabled || external_files_enabled) {
        const unsigned hotNumbers[]={__NR_ioctl,__NR_fcntl,
            __NR_read,__NR_readv,__NR_pread64,__NR_preadv,__NR_preadv2,
            __NR_write,__NR_writev,__NR_pwrite64,__NR_pwritev,__NR_pwritev2};
        for(unsigned i=0;i<sizeof(hotNumbers)/sizeof(hotNumbers[0]);i++) {
            JUMP(BPF_JMP|BPF_JEQ|BPF_K,hotNumbers[i],0,1);
            STMT(BPF_RET|BPF_K,SECCOMP_RET_TRAP|FILTER_MARKER);
        }
    }
    if(external_namespace_enabled) {
        const unsigned directoryNumbers[]={__NR_lseek,
            __NR_getsockopt,__NR_setsockopt,__NR_listen,__NR_accept,__NR_accept4,__NR_shutdown,__NR_recvfrom,__NR_recvmsg,__NR_recvmmsg};
        for(unsigned i=0;i<sizeof(directoryNumbers)/sizeof(directoryNumbers[0]);i++) {
            JUMP(BPF_JMP|BPF_JEQ|BPF_K,directoryNumbers[i],0,1);
            STMT(BPF_RET|BPF_K,SECCOMP_RET_TRAP|FILTER_MARKER);
        }
    }
    STMT(BPF_RET|BPF_K,SECCOMP_RET_ALLOW);
    struct sock_fprog program={(unsigned short)used,code};
    long result=raw(__NR_prctl,PR_SET_NO_NEW_PRIVS,1,0,0,0,0);
    if(!result)result=raw(__NR_prctl,PR_SET_SECCOMP,SECCOMP_MODE_FILTER,(long)&program,0,0,0);
    if(result<0)fail("seccomp",result);
#undef STMT
#undef JUMP
}
static uintptr_t align_down(uintptr_t n,size_t page) {return n&~(page-1);}
static uintptr_t align_up(uintptr_t n,size_t page) {return (n+page-1)&~(page-1);}
// Maps the pinned linker, or for a loader-run program its executable. An
// ET_EXEC program keeps its link addresses; *program describes it on return.
struct Program {uintptr_t phdr,phnum,entry;int interpreter;};
static uintptr_t load_elf(const char* path,size_t page,uintptr_t* bias,struct Program* program) {
    long fd=raw(__NR_openat,AT_FDCWD,(long)path,O_RDONLY|O_CLOEXEC,0,0,0);
    if(fd<0)fail("open linker",fd);
    Elf64_Ehdr e;Elf64_Phdr p[MAX_PHDR];
    if(raw(__NR_pread64,fd,(long)&e,sizeof(e),0,0,0)!=sizeof(e) || !elf_header(&e) ||
       !(e.e_type==ET_DYN || (program && e.e_type==ET_EXEC)))
        fail("linker ELF",-ENOEXEC);
    size_t bytes=e.e_phnum*sizeof(p[0]);
    if(raw(__NR_pread64,fd,(long)p,bytes,e.e_phoff,0,0)!=(long)bytes)fail("linker phdr",-ENOEXEC);
    uintptr_t low=UINTPTR_MAX,high=0;
    for(unsigned i=0;i<e.e_phnum;i++)if(p[i].p_type==PT_LOAD) {
        if(p[i].p_vaddr>64*1024*1024 || p[i].p_memsz>64*1024*1024 || p[i].p_filesz>p[i].p_memsz ||
           p[i].p_offset>INT64_MAX || (p[i].p_vaddr%page)!=(p[i].p_offset%page))fail("linker segment",-ENOEXEC);
        uintptr_t start=align_down(p[i].p_vaddr,page),end=align_up(p[i].p_vaddr+p[i].p_memsz,page);
        if(start<low)low=start;if(end>high)high=end;
    }
    if(low==UINTPTR_MAX || high<=low || high-low>64*1024*1024)fail("linker span",-ENOEXEC);
    int fixed=e.e_type==ET_EXEC;
    long reserved=raw(__NR_mmap,fixed?low:0,high-low,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS|(fixed?MAP_FIXED_NOREPLACE:0),-1,0);
    if(reserved<0 || (fixed && (uintptr_t)reserved!=low))fail("reserve linker",reserved<0?reserved:-EEXIST);
    *bias=(uintptr_t)reserved-low;
    if(program) {
        program->phdr=0;program->phnum=e.e_phnum;program->entry=*bias+e.e_entry;program->interpreter=0;
        for(unsigned i=0;i<e.e_phnum;i++) {
            if(p[i].p_type==PT_INTERP)program->interpreter=1;
            if(p[i].p_type==PT_PHDR)program->phdr=*bias+p[i].p_vaddr;
        }
        for(unsigned i=0;!program->phdr && i<e.e_phnum;i++)
            if(p[i].p_type==PT_LOAD && p[i].p_offset<=e.e_phoff && e.e_phoff+bytes<=p[i].p_offset+p[i].p_filesz)
                program->phdr=*bias+p[i].p_vaddr+(e.e_phoff-p[i].p_offset);
        if(!program->phdr)fail("program phdr",-ENOEXEC);
    }
    for(unsigned i=0;i<e.e_phnum;i++)if(p[i].p_type==PT_LOAD && p[i].p_memsz) {
        uintptr_t start=align_down(p[i].p_vaddr,page),file_end=align_up(p[i].p_vaddr+p[i].p_filesz,page);
        uintptr_t end=align_up(p[i].p_vaddr+p[i].p_memsz,page);
        int prot=((p[i].p_flags&PF_R)?PROT_READ:0)|((p[i].p_flags&PF_W)?PROT_WRITE:0)|((p[i].p_flags&PF_X)?PROT_EXEC:0);
        long mapped;
        if(p[i].p_filesz) {
            mapped=raw(__NR_mmap,*bias+start,file_end-start,prot,MAP_PRIVATE|MAP_FIXED,fd,align_down(p[i].p_offset,page));
            if(mapped<0)fail("map linker segment",mapped);
        } else file_end=start;
        if(end>file_end) {
            mapped=raw(__NR_mmap,*bias+file_end,end-file_end,prot,MAP_PRIVATE|MAP_FIXED|MAP_ANONYMOUS,-1,0);
            if(mapped<0)fail("map linker BSS",mapped);
        }
        if(p[i].p_memsz>p[i].p_filesz && p[i].p_filesz && file_end>p[i].p_vaddr+p[i].p_filesz) {
            uintptr_t from=*bias+p[i].p_vaddr+p[i].p_filesz;
            size_t count=file_end-p[i].p_vaddr-p[i].p_filesz;
            if(!(prot&PROT_WRITE))fail("read-only linker BSS tail",-ENOEXEC);
            memset((void*)from,0,count);
        }
    }
    raw(__NR_close,fd,0,0,0,0,0);return *bias+e.e_entry;
}
uintptr_t pocket_loader_start(uintptr_t* stack) {
    root_size=length(pocket_loader_config.root,sizeof(pocket_loader_config.root));
    if(!root_size || root_size==sizeof(pocket_loader_config.root) || pocket_loader_config.root[0]!='/')fail("instance config",-EINVAL);
    uintptr_t argc=*stack;
    if(argc>65536)fail("argc",-E2BIG);
    identity_start(stack,argc);
    uintptr_t at=argc+2;
    if(argc>65536)fail("argc",-E2BIG);
    while(stack[at])if(++at>131072)fail("environment",-E2BIG);
    Elf64_auxv_t* aux=(Elf64_auxv_t*)(stack+at+1);size_t page=0;
    Elf64_auxv_t* base=NULL;
    for(unsigned i=0;i<128 && aux[i].a_type!=AT_NULL;i++) {
        if(aux[i].a_type==AT_PAGESZ)page=aux[i].a_un.a_val;
        if(aux[i].a_type==AT_BASE)base=aux+i;
    }
    if(!base || (page!=4096 && page!=16384))fail("auxv",-ENOEXEC);
    page_size=page;
    host_uid=(unsigned)raw(__NR_getuid,0,0,0,0,0,0);
    struct stat proc_stat;
    if(raw(__NR_newfstatat,AT_FDCWD,(long)"/proc",(long)&proc_stat,0,0,0)==0)proc_dev=proc_stat.st_dev;
    scratch_init();
    char data_path[1280];memcpy(data_path,pocket_loader_config.root,root_size);
    memcpy(data_path+root_size,"/system-data",13);struct stat data_stat;
    data_alias=raw(__NR_newfstatat,AT_FDCWD,(long)data_path,(long)&data_stat,0,0,0)==0 && S_ISDIR(data_stat.st_mode);
    memcpy(data_path+root_size,"/.pocket-readonly-system",sizeof("/.pocket-readonly-system"));
    readonly_view=guest_identity && raw(__NR_newfstatat,AT_FDCWD,(long)data_path,(long)&data_stat,AT_SYMLINK_NOFOLLOW,0,0)==0 && S_ISREG(data_stat.st_mode);
    memcpy(data_path+root_size,POCKET_NETWORK_IDENTITY_MARKER,sizeof(POCKET_NETWORK_IDENTITY_MARKER));
    network_identity_enabled=guest_identity &&
        raw(__NR_newfstatat,AT_FDCWD,(long)data_path,(long)&data_stat,AT_SYMLINK_NOFOLLOW,0,0)==0 &&
        S_ISREG(data_stat.st_mode);
    memcpy(data_path+root_size,"/.pocket-ce-enabled",sizeof("/.pocket-ce-enabled"));
    ce_enabled=raw(__NR_newfstatat,AT_FDCWD,(long)data_path,(long)&data_stat,0,0,0)==0;
    if(ce_enabled) {
        memcpy(data_path+root_size,"/.pocket-ce-layout-12l",sizeof("/.pocket-ce-layout-12l"));
        ce_vendor_enabled=raw(__NR_newfstatat,AT_FDCWD,(long)data_path,(long)&data_stat,AT_SYMLINK_NOFOLLOW,0,0)==0 && S_ISREG(data_stat.st_mode);
        memcpy(data_path+root_size,"/.pocket-ce-device",sizeof("/.pocket-ce-device"));
        long config=raw(__NR_openat,AT_FDCWD,(long)data_path,O_RDONLY|O_CLOEXEC,0,0,0);
        if(config>=0){if(raw(__NR_read,config,(long)&ce_fuse_device,sizeof(ce_fuse_device),0,0,0)!=(long)sizeof(ce_fuse_device))ce_fuse_device=0;raw(__NR_close,config,0,0,0,0,0);}
    }
    module_view_check();external_files_start();
    if(ce_enabled)ce_seed_hints();
    binder_publish_identity();
    install_handler();
    if(pocket_filter_probe(PROBE_INPUT)!=PROBE_OUTPUT)install_filter();
    if(pocket_filter_probe(PROBE_INPUT)!=PROBE_OUTPUT)fail("filter probe",-ENOSYS);
    if(exec_request) {
        size_t n=length(exec_request,PATH_LIMIT);
        if(n==PATH_LIMIT || exec_request[0]!='/')fail("exec target",-ENAMETOOLONG);
        memcpy(exec_target,exec_request,n+1);
        struct Program program;uintptr_t bias;load_elf(exec_target,page,&bias,&program);
        for(unsigned i=0;i<128 && aux[i].a_type!=AT_NULL;i++) {
            if(aux[i].a_type==AT_PHDR)aux[i].a_un.a_val=program.phdr;
            if(aux[i].a_type==AT_PHNUM)aux[i].a_un.a_val=program.phnum;
            if(aux[i].a_type==AT_ENTRY)aux[i].a_un.a_val=program.entry;
        }
        if(!program.interpreter) {base->a_un.a_val=0;return program.entry;}
    }
    uintptr_t bias,entry=load_elf(pocket_loader_config.linker,page,&bias,NULL);base->a_un.a_val=bias;
    return entry;
}
