// helper_pixels.c: part of helper_pixels.sh. Translates every pixel program of a list on the production route up to the converter; [HELPER_GAPS] lines (dxil_emit.c) on stderr.
#include "shader.h"
#include "xn_between.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
static char cur[20];
extern int (*gpuc2DxilBlobTap)(const uint8_t *, size_t);
static int tapped;
static void hook(int w){if(w==XN_BETWEEN_OUTSIDE_BEGIN){fprintf(stderr,"[DONE] %s text\n",cur);_exit(0);}}
static int tap(const uint8_t*b,size_t n){fprintf(stderr,"[DONE] %s converter\n",cur);_exit(0);}
int main(int c,char**v){char f[600];gpuc2DxilBlobTap=tap;xnBetweenSet(hook);FILE*l=fopen(v[1],"r");
 while(fgets(f,600,l)){f[strcspn(f,"\n")]=0;FILE*p=fopen(f,"rb");if(!p)continue;fseek(p,0,2);size_t n=ftell(p);rewind(p);uint8_t*b=malloc(n);fread(b,1,n,p);fclose(p);tapped=0;
  const char*s=strrchr(f,'/')+1;fprintf(stderr,"[SCAN] %.16s\n",s);
  snprintf(cur,20,"%.16s",s);pid_t k=fork();if(k){int st;waitpid(k,&st,0);if(st)fprintf(stderr,"[DIED] %s %d\n",cur,st);free(b);continue;}alarm(60);
  ShaderCompileOpts o={0};o.flags=SHADER_OPT_ENGINE_ABI|shaderEnvFlags()|SHADER_OPT_NATIVE_BIND|SHADER_OPT_FAST_MATH|(c>2?(uint32_t)strtoul(v[2],0,0):0u);
  ShaderOutput r;memset(&r,0,sizeof r);ShaderErr e=shaderCompile(b,n,&o,&r);fprintf(stderr,"[DONE] %.16s err %d tapped %d why '%s'\n",s,e,tapped,r.why);_exit(0);}
 return 0;}
