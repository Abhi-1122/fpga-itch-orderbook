// div100_check: proves (x * 671089) >> 26 == x / 100 for every x < 2^20 (used in hls/ob_kernel.cpp).
#include <cstdio>
#include <cstdint>
int main(){ // smallest (M,S) with floor(x*M >> S) == x/100 for every x < 2^20
 for(int S=10;S<40;S++){ uint64_t M=((1ull<<S)+99)/100; bool ok=true;
  for(uint64_t x=0;x<(1u<<20)&&ok;x++) ok = ((x*M)>>S)==x/100;
  if(ok){printf("x/100 == (x*%llu)>>%d for all x < 2^20 (M has %d bits)\n",(unsigned long long)M,S,64-__builtin_clzll(M));return 0;}}}
