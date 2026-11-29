/* nn::pl shared fonts: the verified system BFTTF files laid out back to back as in the pl shared memory.
   GetSharedFontAddress points 8 bytes past each file start (after the BFTTF header), as the SDK adds the
   service-provided offset to the shared memory base; the size is the decoded font size. */
#include "runtime.h"
#include "shared_fonts_config.h"
#include "shared_fonts_data.h"
#include <CommonCrypto/CommonDigest.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __OHOS__
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
typedef struct{const char *path;uint64_t file_bytes,font_bytes;const char *sha256;} FontRow;
static const FontRow rows[SHARED_FONT_COUNT]={SHARED_FONT_ROWS};
static uint8_t *region;static uint64_t offsets[SHARED_FONT_COUNT];
static const uint8_t *ohos_font_ptr[SHARED_FONT_COUNT];
static size_t ohos_font_len[SHARED_FONT_COUNT];
static pthread_once_t once=PTHREAD_ONCE_INIT;
static void need(int c,const char *m){if(!c)runtime_fail(m);}
#ifdef __OHOS__
static const uint8_t *mmap_sys_ttf(const char *path, size_t *out_len) {
 int fd = open(path, O_RDONLY);
 if (fd < 0) return NULL;
 struct stat st;
 if (fstat(fd, &st) != 0 || st.st_size < 1024) { close(fd); return NULL; }
 void *p = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
 close(fd);
 if (p == MAP_FAILED) return NULL;
 const uint8_t *b = (const uint8_t *)p;
 if (!((b[0]==0&&b[1]==1&&b[2]==0&&b[3]==0) || (b[0]=='O'&&b[1]=='T'&&b[2]=='T'&&b[3]=='O'))) {
  munmap(p, (size_t)st.st_size);
  return NULL;
 }
 *out_len = (size_t)st.st_size;
 return b;
}
#endif
static void load(void){
 /* Bayonetta 3: the NSPs do not carry the system fonts; scripts/prepare_runtime.py leaves the rows empty without them. */
 if(!rows[0].path[0])runtime_fail("the game asked for the system shared fonts: extract them from your own Switch firmware to Odyssey_build/extracted/firmware/shared-fonts (scripts/extract_shared_fonts.py) and run scripts/prepare_runtime.py again");
 uint64_t total=0;for(int i=0;i<SHARED_FONT_COUNT;i++)total+=rows[i].file_bytes;
 region=malloc(total);need(region!=NULL,"shared font memory");
 uint64_t at=0;
 for(int i=0;i<SHARED_FONT_COUNT;i++){
  if(rows[i].path[0]==':'){   /* ":embedded:N": Windows-TTF stand-ins baked in by game-work/make_shared_fonts.py */
   memcpy(region+at,SHARED_FONT_DATA+SHARED_FONT_DATA_OFF[i],(size_t)rows[i].file_bytes);
  }else{
  /* TOTK_SHARED_FONTS=<dir>: the same verified files in another directory (iOS: copied into the app's Documents). */
  char path[4096];const char *dir=getenv("TOTK_SHARED_FONTS"),*base=strrchr(rows[i].path,'/');
  if(dir)need(snprintf(path,sizeof path,"%s/%s",dir,base?base+1:rows[i].path)<(int)sizeof path,"shared font path");
  FILE *f=fopen(dir?path:rows[i].path,"rb");need(f!=NULL,"open shared font");
  need(fread(region+at,1,rows[i].file_bytes,f)==rows[i].file_bytes&&fgetc(f)==EOF,"shared font size");fclose(f);
  }
  uint8_t d[32];char hex[65];CC_SHA256(region+at,(CC_LONG)rows[i].file_bytes,d);for(int k=0;k<32;k++)snprintf(hex+k*2,3,"%02x",d[k]);
  need(!strcmp(hex,rows[i].sha256),"shared font integrity mismatch");
  /* BFTTF stores each big-endian payload word XORed with the key encoded in
     its first word. The Switch pl service exposes decoded sfnt bytes. */
  uint8_t *font=region+at+8,*header=region+at;
  uint32_t encoded=((uint32_t)header[0]<<24)|((uint32_t)header[1]<<16)|((uint32_t)header[2]<<8)|header[3];
  uint32_t key=encoded^0x7f9a0218u;
  need(rows[i].font_bytes+8==rows[i].file_bytes,"shared font BFTTF length");
  for(uint64_t j=0;j<rows[i].font_bytes;j++)font[j]^=(uint8_t)(key>>(24-8*(j&3)));
  need((font[0]==0&&font[1]==1&&font[2]==0&&font[3]==0)||
       (font[0]=='O'&&font[1]=='T'&&font[2]=='T'&&font[3]=='O'),"shared font decoded sfnt header");
  offsets[i]=at+8;at+=rows[i].file_bytes;
 }
#ifdef __OHOS__
 /* Replace the 6.7 KB empty CJK placeholders (slots 1/2=SC, 3=TC) with HarmonyOS's native CJK system fonts
    via read-only mmap so system-font Chinese text (e.g. SMO Language menu) renders cleanly without "????". */
 size_t sc_len = 0, tc_len = 0;
 const uint8_t *sc = mmap_sys_ttf("/system/fonts/HarmonyOS_Sans_SC.ttf", &sc_len);
 if (sc && SHARED_FONT_COUNT > 2) {
  ohos_font_ptr[1] = sc; ohos_font_len[1] = sc_len;
  ohos_font_ptr[2] = sc; ohos_font_len[2] = sc_len;
  fprintf(stderr, "[totk] shared font SC mapped /system/fonts/HarmonyOS_Sans_SC.ttf (%zu bytes)\n", sc_len);
 }
 const uint8_t *tc = mmap_sys_ttf("/system/fonts/HarmonyOS_Sans_TC.ttf", &tc_len);
 if (tc && SHARED_FONT_COUNT > 3) {
  ohos_font_ptr[3] = tc; ohos_font_len[3] = tc_len;
  fprintf(stderr, "[totk] shared font TC mapped /system/fonts/HarmonyOS_Sans_TC.ttf (%zu bytes)\n", tc_len);
 }
#endif
 fprintf(stderr,"[totk] shared fonts loaded: %d fonts, %llu bytes\n",SHARED_FONT_COUNT,(unsigned long long)total);
}
static int valid(int type){if(type<0||type>=SHARED_FONT_COUNT)runtime_fail("invalid shared font type");pthread_once(&once,load);return type;}
static int load_state(int type){valid(type);return 1;}   /* SharedFontLoadState_Loaded */
static const void *address(int type){int i=valid(type);return ohos_font_ptr[i]?ohos_font_ptr[i]:(region+offsets[i]);}
static size_t size(int type){int i=valid(type);return ohos_font_ptr[i]?ohos_font_len[i]:(size_t)rows[i].font_bytes;}
void *runtime_font_override(const char *name){
 static const struct{const char *name;void *fn;} entries[]={
  {"_ZN2nn2pl22GetSharedFontLoadStateENS0_14SharedFontTypeE",load_state},
  {"_ZN2nn2pl20GetSharedFontAddressENS0_14SharedFontTypeE",address},
  {"_ZN2nn2pl17GetSharedFontSizeENS0_14SharedFontTypeE",size}};
 for(unsigned i=0;i<sizeof(entries)/sizeof(*entries);i++)if(!strcmp(name,entries[i].name))return entries[i].fn;return NULL;
}
