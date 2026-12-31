#define STB_VORBIS_NO_STDIO 1
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include "/home/hatch/workspace/parrot-yarg/src/stb_vorbis.inc"
int main(int argc,char**argv){
 FILE*f=fopen(argv[1],"rb"); fseek(f,0,SEEK_END); long n=ftell(f); fseek(f,0,SEEK_SET);
 unsigned char*buf=malloc(n); fread(buf,1,n,f); fclose(f);
 // try alloc sizes descending to find minimum that opens+decodes
 for(int allocsz=512*1024; allocsz>=32*1024; allocsz/=2){
   char*mem=malloc(allocsz); stb_vorbis_alloc a={mem,allocsz}; int used=0,err=0;
   stb_vorbis*v=stb_vorbis_open_pushdata(buf,131072,&used,&err,&a);
   if(!v){printf("alloc %d open fail err %d\n",allocsz,err);free(mem);continue;}
   stb_vorbis_info inf=stb_vorbis_get_info(v);
   printf("alloc %d OK ch=%d rate=%u setup=%u setuptemp=%u temp=%u maxframe=%d used=%d\n",allocsz,inf.channels,inf.sample_rate,inf.setup_memory_required,inf.setup_temp_memory_required,inf.temp_memory_required,inf.max_frame_size,used);
   stb_vorbis_close(v); free(mem);
 }
 // full decode, mixdown, resample 5945 like plugin, stats + timing
 char*mem=malloc(512*1024); stb_vorbis_alloc a={mem,512*1024}; int used=0,err=0;
 stb_vorbis*v=stb_vorbis_open_pushdata(buf,131072,&used,&err,&a);
 if(!v){printf("open fail %d\n",err);return 1;}
 long pos=used; long total_in=0,total_out=0; double peak=0,sumsq=0,lp=0,acc=0; int accn=0,phase=0; long clipped=0;
 struct timespec t0,t1; clock_gettime(CLOCK_MONOTONIC,&t0);
 while(pos<n){
   float**out; int ch=0,samples=0;
   int u=stb_vorbis_decode_frame_pushdata(v,buf+pos,n-pos,&ch,&out,&samples);
   if(u>0)pos+=u;
   if(samples>0&&ch>0){ total_in+=samples;
     for(int i=0;i<samples;i++){ double mono=0; for(int c=0;c<ch;c++)mono+=out[c][i]; mono/=ch;
       lp+=0.32*(mono-lp); acc+=lp; accn++; phase+=5945;
       if(phase>=44100){phase-=44100; double val=accn?acc/accn:0; acc=0;accn=0;
         double vv=val*2.4; vv=vv/(1+fabs(vv)*0.35); if(fabs(vv)>0.99)clipped++;
         if(fabs(vv)>peak)peak=fabs(vv); sumsq+=vv*vv; total_out++; }
     }
   } else if(!u) break;
 }
 clock_gettime(CLOCK_MONOTONIC,&t1);
 double sec=(t1.tv_sec-t0.tv_sec)+(t1.tv_nsec-t0.tv_nsec)/1e9;
 printf("decoded in=%ld (%.1fs) out5945=%ld cache8bit=%ldB peak=%.3f rms=%.3f clipped=%ld host_time=%.2fs (%.0fx realtime host)\n",
  total_in,total_in/44100.0,total_out,total_out+20,peak,sqrt(sumsq/total_out),clipped,sec,(total_in/44100.0)/sec);
 return 0;
}
