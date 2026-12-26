// canary SECONDS CORE: how fast one core computes and reads its L2, the L3 and DRAM, by how busy the relay is.
// One line per kind: ns per step, as the mean over all samples and over the samples taken in fan-out bursts.
#define _GNU_SOURCE
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static uint64_t now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec*1000000000ull+t.tv_nsec;}
static void **ring(size_t bytes){size_t n=bytes/64;char*p=aligned_alloc(1<<21,(bytes+(1<<21)-1)&~((size_t)(1<<21)-1));
  uint32_t*o=malloc(n*4);for(size_t i=0;i<n;i++)o[i]=i;for(size_t i=n-1;i;i--){size_t j=((uint64_t)rand()<<16^rand())%i;uint32_t t=o[i];o[i]=o[j];o[j]=t;}
  for(size_t i=0;i<n;i++)*(void**)(p+64ul*o[i])=p+64ul*o[(i+1)%n];free(o);return(void**)p;}
static int cmp(const void*a,const void*b){double x=*(double*)a,y=*(double*)b;return(x>y)-(x<y);}
int main(int c,char**v){(void)c;double secs=atof(v[1]);cpu_set_t s;CPU_ZERO(&s);CPU_SET(atoi(v[2]),&s);sched_setaffinity(0,sizeof s,&s);
  const char*name[]={"compute","L1 32K","L2 256K","L3 4M","DRAM 256M"};size_t size[]={0,32<<10,256<<10,4<<20,256<<20};int steps[]={4000,2000,1500,200,100};
  void**p[5]={0};for(int i=1;i<5;i++)p[i]=ring(size[i]);
  static double r[5][2000000];static size_t n[5];uint64_t end=now()+secs*1e9;volatile uint64_t sink=1;
  while(now()<end)for(int k=0;k<5;k++){uint64_t t=now();if(k==0){uint64_t x=sink;for(int i=0;i<steps[0];i++){x=x*6364136223846793005ull+1442695040888963407ull;__asm__(""::"r"(x));}sink=x;}
    else{void**q=p[k];for(int i=0;i<steps[k];i++)q=(void**)*q;__asm__ volatile(""::"r"(q));p[k]=q;}
    double d=(double)(now()-t)/steps[k];if(n[k]<2000000)r[k][n[k]++]=d;}
  for(int k=0;k<5;k++){double m=0;for(size_t i=0;i<n[k];i++)m+=r[k][i];qsort(r[k],n[k],8,cmp);size_t N=n[k];double t=0;size_t a=N*95/100,b=N*99/100;for(size_t i=a;i<b;i++)t+=r[k][i];
    printf("  canary %-9s mean %.3f p50 %.3f p90 %.3f p95-99 %.3f ns/step\n",name[k],m/N,r[k][N/2],r[k][N*9/10],t/(b-a));}
}
