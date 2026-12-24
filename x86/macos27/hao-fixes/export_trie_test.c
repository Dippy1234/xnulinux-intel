#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include LOOKUP
static long find(const uint8_t *t, size_t n, const char *name){
  const uint8_t *p=export_trie_terminal(t,t+n,name); if(!p) return -1;
  bool bad=false; const uint8_t *q=p; uint64_t term=read_uleb(&q,t+n,&bad); if(!term||bad) return -1;
  read_uleb(&q,t+n,&bad); uint64_t off=read_uleb(&q,t+n,&bad); return bad?-1:(long)off; }
static const uint8_t prefix1[] = {0, 1, '_', 'f', 'o', 'o', 0, 8, 0, 2, 'b', 'a', 'r', 0, 17, 0, 21, 2, 0, 0x40, 0, 2, 0, 0x50, 1, 'b', 'a', 'z', 0, 30, 2, 0, 0x60, 0 };
static const uint8_t prefix2[] = {0, 1, '_', 'f', 'o', 'o', 0, 8, 0, 2, 0, 17, 'b', 'a', 'r', 0, 30, 2, 0, 0x50, 1, 'b', 'a', 'z', 0, 26, 2, 0, 0x60, 0, 2, 0, 0x40, 0 };
static const uint8_t prefix3[] = {0, 1, '_', 'f', 'o', 'o', 0, 8, 0, 2, 'b', 'a', 'r', 0, 17, 0, 24, 0, 1, 'b', 'a', 'z', 0, 33, 2, 0, 0x50, 1, 'b', 'a', 'r', 0, 37, 2, 0, 0x60, 0, 2, 0, 0x40, 0 };
/* GOG's case: _BIO_new (terminal on the empty edge's child) beside _BIO_new_file */
static const uint8_t gog[] = {0,1,'_','B','I','O','_','n','e','w',0,12, 0,2,0,23,'_','f','i','l','e',0,27, 2,0,0x10,0, 2,0,0x20,0};
static const uint8_t cyc[]={0,1,0,0}, cyc2[]={0,1,'_',0,0}, past[]={0,1,'_',0,0x7f}, trunc_[]={0x80};
int main(void){ int f=0;
 const uint8_t *T[3]={prefix1,prefix2,prefix3}; size_t N[3]={sizeof prefix1,sizeof prefix2,sizeof prefix3};
 for(int k=0;k<3;k++){ bool ok=find(T[k],N[k],"_foo")==0x50&&find(T[k],N[k],"_foobar")==0x40&&find(T[k],N[k],k<2?"_foobaz":"_foobarbaz")==0x60
   &&find(T[k],N[k],"_fo")<0&&find(T[k],N[k],"_foob")<0&&find(T[k],N[k],"_foobarx")<0&&find(T[k],N[k],"_foobazx")<0;
   printf("%s prefix table %d\n",ok?"PASS":"FAIL",k+1); f+=!ok; }
 bool g=find(gog,sizeof gog,"_BIO_new")==0x10&&find(gog,sizeof gog,"_BIO_new_file")==0x20&&find(gog,sizeof gog,"_BIO_ne")<0&&find(gog,sizeof gog,"_BIO_new_")<0;
 printf("%s GOG-style _BIO_new beside _BIO_new_file\n",g?"PASS":"FAIL"); f+=!g;
 bool c=find(cyc,4,"_x")<0&&find(cyc,4,"")<0&&find(cyc2,5,"______________________________x")<0&&find(past,5,"_x")<0&&find(trunc_,1,"_x")<0;
 printf("%s broken tables (loops, past the end, cut short) end without an answer\n",c?"PASS":"FAIL"); f+=!c;
 printf("%d failed\n",f); return f; }
