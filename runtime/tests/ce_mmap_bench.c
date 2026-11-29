// SPDX-License-Identifier: GPL-3.0-only
// Run under the guest loader with CE enabled; reports mapping contention.
#include <sys/mman.h>
#include <time.h>
#include <stdio.h>
#include <pthread.h>
#include <stdlib.h>

static void* work(void* unused) {
    (void)unused;
    for(int i=0;i<4000;i++) {
        void* p=mmap(NULL,4096,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
        if(p==MAP_FAILED)abort();
        *(volatile char*)p=1;
        if(munmap(p,4096))abort();
    }
    return NULL;
}
int main(void) {
    struct timespec start,end;pthread_t threads[4];
    if(clock_gettime(CLOCK_MONOTONIC,&start))abort();
    for(int i=0;i<4;i++)if(pthread_create(&threads[i],NULL,work,NULL))abort();
    for(int i=0;i<4;i++)if(pthread_join(threads[i],NULL))abort();
    if(clock_gettime(CLOCK_MONOTONIC,&end))abort();
    printf("anonymous_mmap_4_threads_16000_ops_ms=%.3f\n",
           (end.tv_sec-start.tv_sec)*1000.0+(end.tv_nsec-start.tv_nsec)/1e6);
    return 0;
}
