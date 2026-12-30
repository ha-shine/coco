#define XXH_INLINE_ALL
#include "src/xxhash.h"
#include <llvm-c/blake3.h>
#include <stdio.h>
#include <assert.h>
#include <time.h>
#ifdef VARIANT
XXH128_hash_t VARIANT(const void *p, size_t n) { return XXH3_128bits(p,n); }
#else
typedef XXH128_hash_t fn(const void *, size_t);
extern fn sse, avx2, avx512;
static XXH128_hash_t blake(const void *p, size_t n) {
    XXH128_hash_t r; llvm_blake3_hasher h;
    llvm_blake3_hasher_init(&h); llvm_blake3_hasher_update(&h,p,n);
    llvm_blake3_hasher_finalize(&h,(uint8_t *)&r,sizeof r); return r;
}
static double stamp(void) { struct timespec s; clock_gettime(CLOCK_MONOTONIC,&s); return s.tv_sec + s.tv_nsec*1e-9; }
int main(void) {
    struct {void *p; size_t n;} inputs[10000];
    int count=0; size_t total=0; char path[8192];
    while(fgets(path,sizeof path,stdin)) {
        path[strcspn(path,"\n")]=0; FILE *f=fopen(path,"rb"); if(!f){perror(path);return 1;}
        fseek(f,0,SEEK_END); long n=ftell(f);rewind(f);assert(n>=0 && count<10000);
        void *p=malloc(n+1);assert(fread(p,1,n,f)==(size_t)n);fclose(f);
        inputs[count].p=p;inputs[count++].n=n;total+=n;
        assert(XXH128_isEqual(sse(p,n),avx2(p,n)) && XXH128_isEqual(sse(p,n),avx512(p,n)));
    }
    fn *funcs[]={sse,avx2,avx512,blake}; char *names[]={"sse2","avx2","avx512","blake3"};
    fprintf(stderr,"%d files %zu bytes\n",count,total);
    for(int r=-1;r<12;r++) for(int z=0;z<4;z++) {
        int k=(r+z+4)%4; uint64_t a=0,b=0;int reps=40;
        double t=stamp();
        for(int rep=0;rep<reps;rep++)for(int i=0;i<count;i++) {
            XXH128_hash_t x=funcs[k](inputs[i].p,inputs[i].n);a+=x.low64;b+=x.high64;
        }
        double elapsed=stamp()-t;
        printf("%d %s %.6f %016lx%016lx\n",r,names[k],elapsed*1e3/reps,a,b);
    }
}
#endif
