/* sms_identity.c - see sms_identity.h. */
#include "sms_identity.h"
#include "glue.h"
#include "recomp_mod.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#else
#include <unistd.h>
#endif

static uint8_t s_build[32], s_rom[32];
static char s_build_hex[65], s_rom_hex[65];
static int s_ready, s_build_ready;

static void hex(const uint8_t *b, char *out){
    static const char d[]="0123456789abcdef";
    for(int i=0;i<32;i++){out[2*i]=d[b[i]>>4];out[2*i+1]=d[b[i]&15];}
    out[64]=0;
}
static FILE *open_self(void){
#if defined(_WIN32)
    wchar_t path[32768];DWORD n=GetModuleFileNameW(NULL,path,32768);
    if(!n||n>=32768)return NULL;
    return _wfopen(path,L"rb");
#elif defined(__APPLE__)
    char path[4096];uint32_t size=sizeof path;
    if(_NSGetExecutablePath(path,&size)!=0)return NULL;
    return fopen(path,"rb");
#else
    return fopen("/proc/self/exe","rb");
#endif
}
int sms_identity_init_build(void){
    if(s_build_ready)return 1;
    FILE *f=open_self();
    if(!f){fprintf(stderr,"[identity] cannot read the executable\n");return 0;}
    size_t cap=1<<20,n=0;uint8_t *buf=(uint8_t*)malloc(cap);
    for(size_t got;buf&&(got=fread(buf+n,1,cap-n,f))>0;){
        n+=got;
        if(n==cap){uint8_t *next=(uint8_t*)realloc(buf,cap*2);if(!next){free(buf);buf=NULL;break;}buf=next;cap*=2;}
    }
    fclose(f);
    if(!buf||!rmod_sha256_bytes(buf,n,s_build)){free(buf);fprintf(stderr,"[identity] cannot hash the executable\n");return 0;}
    free(buf);
    hex(s_build,s_build_hex);
    s_build_ready=1;return 1;
}
int sms_identity_init(void){
    if(s_ready)return 1;
    if(!sms_identity_init_build())return 0;
    size_t rn;const uint8_t *rom=glue_original_image(&rn);
    if(!rom||!rmod_sha256_bytes(rom,rn,s_rom))return 0;
    hex(s_rom,s_rom_hex);
    s_ready=1;return 1;
}
const char *sms_identity_build_hex(void){return s_build_hex;}
const uint8_t *sms_identity_build_sha(void){return s_build;}
uint32_t sms_identity_build_fp32(void){
    uint32_t h=0;for(int i=0;i<32;i+=4)h^=(uint32_t)s_build[i]|(uint32_t)s_build[i+1]<<8|(uint32_t)s_build[i+2]<<16|(uint32_t)s_build[i+3]<<24;
    return h?h:1u;
}
const char *sms_identity_rom_hex(void){return s_rom_hex;}
const uint8_t *sms_identity_rom_sha(void){return s_rom;}
