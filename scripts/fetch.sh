#!/bin/bash
# fetch.sh <url> <size> <out> [parts]: parallel resumable range download (server throttles per connection)
URL=$1; SIZE=$2; OUT=$3; P=${4:-8}; CH=$(( (SIZE + P - 1) / P ))
for i in $(seq 0 $((P-1))); do
  s=$((i*CH)); e=$(( (i+1)*CH - 1 )); [ $e -ge $SIZE ] && e=$((SIZE-1)); want=$((e-s+1))
  ( until [ -f $OUT.part$i ] && [ $(stat -c%s $OUT.part$i) -ge $want ]; do
      have=$( [ -f $OUT.part$i ] && stat -c%s $OUT.part$i || echo 0 )
      curl -sf --max-time 1800 -r $((s+have))-$e "$URL" >> $OUT.part$i
    done ) &
done
wait
cat $(for i in $(seq 0 $((P-1))); do echo $OUT.part$i; done) > $OUT && [ $(stat -c%s $OUT) -eq $SIZE ] && rm $OUT.part* && echo DONE $OUT
