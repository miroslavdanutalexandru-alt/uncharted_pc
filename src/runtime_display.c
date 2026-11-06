/* The games' display configuration: one init function per executable stores the screen size
 * (1920x1080), the aspect ratio (16:9 as a float) and the sizes derived from it into a global
 * settings block that the whole renderer reads. Rewriting the immediates of that function
 * makes the game allocate and render everything at another size.
 *
 * BB_GAME_RES=WxH   the game's render and display size (default: untouched, 1920x1080).
 *
 * The init function is found by its code, not by an offset, so every version of the three
 * executables is covered:  mov [r+8],1920  mov [r+0xc],1080 ... stores of 1920/1080 at
 * +0x18/+0x1c, +0x24/+0x28, +0x38/+0x3c, the aspect 0x3fe38e39 at +0x20/+0x2c, and the two
 * values derived from the size (1920/8 and 1080/4) at +0x40/+0x44.
 *
 * Larger targets need a larger GPU memory budget (see grow_budget): run.py computes the
 * amounts (BB_GAME_RT_MB, BB_GAME_RT2_MB, BB_GAME_FREE_MB) and the system direct memory. */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void put32(unsigned char *p, uint32_t v) { memcpy(p,&v,4); }
static uint32_t get32(const unsigned char *p) { uint32_t v; memcpy(&v,p,4); return v; }
static uint32_t float_bits(float f) { uint32_t v; memcpy(&v,&f,4); return v; }

/* One size block: `start` is the first store (mov [r+8],1920). Patches the stores in the next
 * `window` bytes that match the known (disp, immediate) pairs; returns how many it changed. */
/* BB_GAME_SKIP=0x38,0x18: block fields (displacements) left at 1920x1080 (diagnostics). */
static uint64_t skip_disp;
static int patch_block(unsigned char *code, size_t start, size_t window, size_t size, uint32_t w, uint32_t h) {
    const unsigned char reg=code[start+1];
    int changed=0;
    uint32_t aspect=float_bits((float)w/(float)h);
    for (size_t i=start;i+7<=start+window && i+7<=size;++i) {
        if (code[i]==0xc7 && code[i+1]==reg) {            /* mov dword [r+disp8], imm32 */
            const unsigned disp=code[i+2];
            const uint32_t imm=get32(code+i+3);
            uint32_t value=imm;
            if (imm==1920 && (disp==0x08 || disp==0x18 || disp==0x24 || disp==0x38)) value=w;
            else if (imm==1080 && (disp==0x0c || disp==0x1c || disp==0x28 || disp==0x3c)) value=h;
            else if (imm==0x3fe38e39 && (disp==0x20 || disp==0x2c)) value=aspect;
            else if (imm==0xf0 && disp==0x40) value=(w+7)/8;
            else if (imm==0x10e && disp==0x44) value=(h+3)/4;
            if (value!=imm && !(skip_disp>>(disp/4)&1)) { put32(code+i+3,value); ++changed; i+=6; }
        } else if (i+10<=size && code[i]==0x48 && code[i+1]==0xb8 && get32(code+i+2)==1920 && get32(code+i+6)==1080) {
            put32(code+i+2,w); put32(code+i+6,h); ++changed;   /* movabs rax, (1080<<32)|1920 -> [r+0x38] */
            i+=9;
        }
    }
    return changed;
}

/* The memory budget table of each executable (module data): entries {u32 id, u32 type, u64 size,
 * u64 alignment, char *name} of 32 bytes that end at id 0. The game checks that every type's
 * entries add up to a constant (type 2: the system direct memory, 4608 MiB, whose entry 3 is
 * the GPU pool; type 6: the GPU pool's heaps). The heaps that hold the render targets are
 * entry 133 (497 MiB; 561 in Uncharted 3) and entry 132 (140 MiB) of type 6; entry 14 is the
 * pool's unreserved remainder. Their allocation failures name them ("Render Target Heap").
 * The pool is one arena whose size the game keeps in 32 bits: it must stay below 4 GiB. */
static int change_entry(unsigned char *image, uint64_t image_size, uint32_t id, uint32_t type, uint64_t min_mb, uint64_t max_mb,
                        int64_t delta_mb, const char *what) {
    int changed=0;
    for (uint64_t i=0;i+32<=image_size;i+=8) {
        if (get32(image+i)!=id || get32(image+i+4)!=type) continue;
        uint64_t size, alignment;
        memcpy(&size,image+i+8,8); memcpy(&alignment,image+i+16,8);
        if (alignment==0 || (alignment&(alignment-1)) || size<(min_mb<<20) || size>(max_mb<<20)) continue;
        if (delta_mb<0 && size<((uint64_t)(-delta_mb)<<20)) continue;
        size=(uint64_t)((int64_t)size+(delta_mb<<20));
        memcpy(image+i+8,&size,8);
        printf("Display: %s (image offset %#llx) %+lld MiB, now %llu MiB\n",what,(unsigned long long)i,(long long)delta_mb,
               (unsigned long long)(size>>20));
        ++changed;
    }
    return changed;
}

static int64_t env_mb(const char *name) {
    const char *v=getenv(name);
    return v && *v ? (int64_t)strtoll(v,NULL,10) : 0;
}

/* Each big heap is allocated by the allocator its entry's type names (the heap setup passes the type as the
 * allocator id: type 6 the GPU pool, type 5 the memory of entry 2). Changing the type moves the heap; returns its MiB. */
static int64_t move_entry(unsigned char *image, uint64_t image_size, uint32_t id, uint32_t from, uint32_t to,
                          uint64_t min_mb, uint64_t max_mb, const char *what) {
    int64_t moved=0;
    for (uint64_t i=0;i+32<=image_size;i+=8) {
        if (get32(image+i)!=id || get32(image+i+4)!=from) continue;
        uint64_t size, alignment;
        memcpy(&size,image+i+8,8); memcpy(&alignment,image+i+16,8);
        if (alignment==0 || (alignment&(alignment-1)) || size<(min_mb<<20) || size>(max_mb<<20) || (size&0xfffff)) continue;
        if (moved) { printf("Display: %s found twice, not moved\n",what); return -1; }
        put32(image+i+4,to);
        moved=(int64_t)(size>>20);
        printf("Display: %s (image offset %#llx, %lld MiB) moved from type %u to type %u\n",what,(unsigned long long)i,(long long)moved,from,to);
    }
    return moved;
}

static void grow_budget(unsigned char *image, uint64_t image_size) {
    const int64_t rt=env_mb("BB_GAME_RT_MB"), rt2=env_mb("BB_GAME_RT2_MB"), freed=env_mb("BB_GAME_FREE_MB"), tex=env_mb("BB_GAME_TEX_MB");
    const int64_t rgpu=env_mb("BB_GAME_RGPU_MB"), tex_sys=env_mb("BB_GAME_TEX_SYS");
    int64_t pool=rt+rt2-freed-tex;
    if (!rt && !rt2 && !freed && !tex && !rgpu && tex_sys<=0) return;
    if (rt) change_entry(image,image_size,133,6,300,1500,rt,"render target heap");
    if (rt2) change_entry(image,image_size,132,6,100,1000,rt2,"second render target heap");
    if (freed) change_entry(image,image_size,14,6,(uint64_t)freed+4,1000,-freed,"unreserved GPU memory");
    if (tex) change_entry(image,image_size,134,6,(uint64_t)tex+256,2000,-tex,"texture heap");
    /* BB_GAME_TEX_SYS=1: the texture heap (entry 134, 1260 MiB) comes from entry 2's memory instead of the
       GPU pool, whose arena must stay below 4 GiB: at 4K it keeps its full size. */
    int64_t moved=0;
    if (tex_sys>0) {
        moved=move_entry(image,image_size,134,6,5,256,2000,"texture heap");
        if (moved<0) moved=0;
        pool-=moved;
    }
    if (pool) change_entry(image,image_size,3,2,1000,4000,pool,"GPU memory pool");
    /* "Render To GPU" (entry 130 of type 5, 512 MiB: particles and other per-frame render data) runs out at 4K
       (an 8 MiB particle allocation failed when a movie started); type 5 adds up to entry 2 of type 2. */
    int64_t system=moved;
    if (rgpu>0 && change_entry(image,image_size,130,5,256,1000,rgpu,"render-to-GPU heap")) system+=rgpu;
    if (system) change_entry(image,image_size,2,2,1000,2500,system,"system memory (entry 2)");
    const int64_t total_delta=pool+system;
    /* The memory validation function compares the system total with a constant
       (movabs rdx, 0x120000000 = 4608 MiB): the constant moves with the pool. */
    static const unsigned char total[10]={0x48,0xba,0,0,0,0x20,1,0,0,0};
    for (uint64_t i=0;i+sizeof(total)<=image_size;++i) {
        if (memcmp(image+i,total,sizeof(total))) continue;
        uint64_t value=(uint64_t)((int64_t)0x120000000ll+(total_delta<<20));
        memcpy(image+i+2,&value,8);
        printf("Display: memory total check (image offset %#llx) now %llu MiB\n",(unsigned long long)i,(unsigned long long)(value>>20));
    }
}

/* The movie player gives the video decoder 4 frame buffers of 4 MiB (enough for 1920x1088 NV12) and the
 * games read the decoded frame at their display size, so at larger sizes a frame needs more (BB_GAME_MOVIE_MB;
 * the HLE decoder fits the movie into the display size). Registers differ per executable; the code is:
 *   add r64, 0x400000 / mov qword [slot+0x225c0], 0x400000 / ... mov qword [..], 0x30 ...   (per slot)
 *   add r64, 0x400000 / sub r64, r64 / mov eax, 0xffffffff / and r64, rax                (the offset before them) */
static int patch_movie_slots(unsigned char *image, uint64_t image_size, uint32_t bytes) {
    int patched=0;
    for (uint64_t i=0;i+64<image_size;++i) {
        const unsigned char *p=image+i;
        /* the decode path's check of the frame buffer size: cmp qword [r+0x10], 0x400000 */
        if ((p[0]==0x48 || p[0]==0x49) && p[1]==0x81 && p[2]>=0x78 && p[2]<=0x7f && p[3]==0x10 && get32(p+4)==0x400000) { put32(image+i+4,bytes); ++patched; continue; }
        if (!(p[0]==0x48 || p[0]==0x49 || p[0]==0x4c || p[0]==0x4d) || p[1]!=0x81 || (p[2]&0xf8)!=0xc0 || get32(p+3)!=0x400000) continue;
        int site=0;
        /* per-slot: followed by mov qword [mem], 0x400000 and a store of 0x30 */
        if ((p[7]&0xf8)==0x48 && p[8]==0xc7 && p[9]==0x84 && get32(p+15)==0x400000) {
            for (int k=18;k<56;++k) if (p[k]==0xc7 && p[k+1]==0x84 && get32(p+k+7)==0x30) { site=1; break; }
            if (site) { put32(image+i+3,bytes); put32(image+i+15,bytes); patched+=2; continue; }
        }
        /* offset before the slots: add r, 0x400000 ; sub r, r ; mov eax, 0xffffffff ; and r, rax */
        if ((p[7]&0xf8)==0x48 && p[8]==0x29 && p[10]==0xb8 && get32(p+11)==0xffffffff) { put32(image+i+3,bytes); ++patched; }
    }
    return patched;
}

/* The movie player's CPU memory is a fixed 75 MiB block from an address-space bump allocator that RequestMemory
 * checks the slots against ("usedCpuSize <= totalCpuSize"); slots of 14 MiB (4K) do not fit. The code is:
 *   and rbx, r13 / lea rax, [rbx+0x4b00000] / mov [bump], rax / add rax, 0x4b00000 / ... / mov qword [size], 0x4b00000 */
static int patch_movie_heap(unsigned char *image, uint64_t image_size, uint32_t bytes) {
    static const unsigned char lea[10]={0x4c,0x21,0xeb,0x48,0x8d,0x83,0x00,0x00,0xb0,0x04};
    int patched=0;
    for (uint64_t i=0;i+0x80<image_size;++i) {
        if (memcmp(image+i,lea,sizeof(lea))) continue;
        int add=-1, mov=-1;
        for (int k=10;k<0x20;++k) if (image[i+k]==0x48 && image[i+k+1]==0x05 && get32(image+i+k+2)==0x4b00000) { add=k; break; }
        for (int k=10;k<0x80;++k) if (image[i+k]==0x48 && image[i+k+1]==0xc7 && image[i+k+2]==0x05 && get32(image+i+k+7)==0x4b00000) { mov=k; break; }
        if (add<0 || mov<0) continue;
        put32(image+i+6,bytes); put32(image+i+add+2,bytes); put32(image+i+mov+7,bytes);
        patched+=3;
    }
    return patched;
}

void runtime_display_patch(unsigned char *image, uint64_t image_size) {
    const char *res=getenv("BB_GAME_RES");
    unsigned w=0, h=0;
    if (!res || sscanf(res,"%ux%u",&w,&h)!=2 || w<640 || h<360 || w>7680 || h>4320 || (w==1920 && h==1080)) return;
    w&=~1u; h&=~1u;
    grow_budget(image,image_size);
    for (const char *t=getenv("BB_GAME_SKIP");t && *t;) { char *end; unsigned long d=strtoul(t,&end,16); if (end==t) break; if (d<256) skip_disp|=1ull<<(d/4); t=*end ? end+1 : end; }
    size_t blocks=0, stores=0;
    /* mov dword [r+8],1920 ; mov dword [r+0xc],1080  (same base register) */
    for (uint64_t i=0;i+14<=image_size;++i) {
        if (image[i]!=0xc7 || (image[i+1]&0xf8)!=0x40 || image[i+2]!=0x08 || get32(image+i+3)!=1920) continue;
        if (image[i+7]!=0xc7 || image[i+8]!=image[i+1] || image[i+9]!=0x0c || get32(image+i+10)!=1080) continue;
        stores+=(size_t)patch_block(image,(size_t)i,0x1e0,(size_t)image_size,w,h);
        ++blocks;
    }
    { const int64_t movie=env_mb("BB_GAME_MOVIE_MB");
      if (movie>4) {
          printf("Display: movie frame buffers %lld MiB: %d places\n",(long long)movie,patch_movie_slots(image,image_size,(uint32_t)movie<<20));
          const uint32_t heap=(75u+4u*(uint32_t)(movie-4))<<20;
          printf("Display: movie memory %u MiB: %d places\n",heap>>20,patch_movie_heap(image,image_size,heap));
      } }
    printf("Display: BB_GAME_RES %ux%u: %zu configuration block(s), %zu stores changed\n",w,h,blocks,stores);
}
