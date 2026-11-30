// stall_study: throughput cost of resolving order-table hazards by stalling instead of
// forwarding: bubbles needed so that ops on the same bucket are >= D cycles apart.
//   stall_study <ops.bin>
#include "../common/ops.h"
#include <cstdio>
#include <vector>
static uint32_t h(uint64_t r){return (uint32_t)(((r*0x9E3779B97F4Bull)&0xFFFFFFFFFFFFull)>>34);}   // kernel hash 1
int main(int c,char**v){FILE*f=fopen(v[1],"rb");std::vector<Op> o;Op x;while(fread(&x,16,1,f))o.push_back(x);
 for(int D:{2,4,6,8,10,12}){ std::vector<long> last(1<<14,-1000); long t=0,b=0;
  for(auto&op:o){uint32_t a=h(op_ref(op)); long need=last[a]+D; if(t<need){b+=need-t;t=need;} last[a]=t; t++;}
  printf("D=%2d bubbles %ld (%.2f%% of ops)\n",D,b,100.0*b/o.size());}}
