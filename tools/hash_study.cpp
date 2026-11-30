// hash_study: bucket overflows of one 4-way table vs two-choice (d-left) hashing on real ops.
//   hash_study <ops.bin>   (used to size the kernel order table; see docs/DESIGN.md)
#include "../common/ops.h"
#include <cstdio>
#include <unordered_map>
#include <vector>
static uint32_t mh(uint64_t r,uint64_t K,int bits){return (uint32_t)(((r*K)&0xFFFFFFFFFFFFull)>>(48-bits));}
int main(int c,char**v){FILE*f=fopen(v[1],"rb");std::vector<Op> o;Op x;while(fread(&x,16,1,f))o.push_back(x);
 for(int bits:{10,11,12,13,15,16}) for(int two:{0,1}){ int NBk=1<<bits; std::vector<int> c1(NBk),c2(NBk);
  std::unordered_map<uint64_t,std::pair<int,uint32_t>> live; long over=0; size_t mxl=0; bool rok=false;
  for(auto&op:o){uint64_t r=op_ref(op);unsigned t=op_type(op);
   if(t==OP_ADD||(t==OP_REPL_ADD&&rok)){ if(!op.shares||live.count(r))continue; uint32_t a=mh(r,0x9E3779B97F4Bull,bits),b=mh(r,0xC2B2AE3D27D5ull,bits);
     int slot; if(!two){ if(c1[a]>=4){over++;continue;} c1[a]++; slot=a;} else { if(c1[a]>=4&&c2[b]>=4){over++;continue;} if(c2[b]<c1[a]){c2[b]++;slot=NBk+b;} else {c1[a]++;slot=a;} }
     live[r]={slot,op.shares}; mxl=std::max(mxl,live.size());}
   else if(t>=OP_EXEC&&t<=OP_REPL_DEL){auto it=live.find(r); if(t==OP_REPL_DEL)rok=it!=live.end(); if(it==live.end())continue;
     uint32_t q=(t==OP_EXEC||t==OP_CANCEL)?std::min(op.shares,it->second.second):it->second.second; it->second.second-=q;
     if(!it->second.second){int s=it->second.first; if(s<NBk)c1[s]--; else c2[s-NBk]--; live.erase(it);}}}
  int slots=(two?2:1)*NBk*4; printf("%s %6d slots  max live %zu (load %.0f%%)  overflows %ld\n",two?"2-choice":"1-table ",slots,mxl,100.0*mxl/slots,over);}}
