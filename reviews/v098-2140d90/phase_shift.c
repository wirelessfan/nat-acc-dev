#include "nat_dataplane_spec_v06_3.h"
#include <stdio.h>
#include <string.h>
int main(void){
 nat_sw_elephant_cache_t c;nat_sw_cache_inv_ctrl_t inv;memset(&c,0,sizeof(c));memset(&inv,0,sizeof(inv));
 nat_hot_entry_t e;memset(&e,0,sizeof(e));e.flags=NAT_FLAG_VALID;e.client_gen=1;
 unsigned sets=NAT_SW_ELEPHANT_SETS;
 for(unsigned rep=0;rep<2;++rep)for(unsigned i=0;i<3;++i){unsigned idx=i*sets;if(!nat_sw_cache_lookup(&c,&inv,idx))nat_sw_cache_insert(&c,&inv,idx,0,&e);}
 unsigned hit=0,miss=0;
 for(unsigned rep=0;rep<100;++rep)for(unsigned i=3;i<6;++i){unsigned idx=i*sets;if(nat_sw_cache_lookup(&c,&inv,idx))++hit;else{++miss;nat_sw_cache_insert(&c,&inv,idx,0,&e);}}
 unsigned stale=0;for(unsigned i=0;i<3;++i)stale+=nat_sw_cache_lookup(&c,&inv,i*sets)!=0;
 printf("sets=%u new_hot_hits=%u new_hot_misses=%u stale_old_residents=%u ref_mask=%u\n",sets,hit,miss,stale,c.ref_mask[0]);
 return (hit==0 && stale==3)?1:0;
}
