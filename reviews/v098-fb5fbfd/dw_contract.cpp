// Independent native DW contract checks, using literal Linux v6.12 bit13.
// Plain volatile MMIO models a stuck RESET or a latched hardware error.
#include "u380_dw_axi_dma_drv.h"
#include <cstdio>
#include <cstring>
int main(int argc, char **argv) {
 alignas(8) uint32_t regs[0x800/4] = {};
 u380_dw_dmac_ctx_t ctx{};
 const uintptr_t base=(uintptr_t)regs;
 bool ok=false;
 if(argc>1 && std::strcmp(argv[1],"reset")==0) {
  regs[U380_DW_REG_ID/4]=U380_DW_DMAC_ID_VAL;
  regs[U380_DW_REG_CHEN_L/4]=1;
  ctx.ch[0].in_flight=1; ctx.ch[0].cookie=123;
  int rc=u380_dw_dmac_init(&ctx,base,4,1,1);
  ok=rc==U380_DW_ERR_TIMEOUT && ctx.ch[0].in_flight==1 && regs[U380_DW_REG_CFG/4]==0;
  std::printf("reset rc=%d expected=-4 reset=%u chen=%u cfg=%u in_flight=%u ok=%d\n",rc,regs[U380_DW_REG_RESET/4],regs[U380_DW_REG_CHEN_L/4],regs[U380_DW_REG_CFG/4],ctx.ch[0].in_flight,ok);
 } else {
  ctx.mmio_base=base;ctx.num_chans=4;ctx.reg_map_8_ch=1;
  ctx.ch[0].in_flight=1;ctx.ch[0].total_bytes=256;
  regs[(U380_DW_CHAN_BASE(0)+U380_DW_CH_INTSTATUS)/4]=1U<<13;
  u380_dw_completion_t comp{};
  int reaped=u380_dw_reap(&ctx,0,&comp);
  ok=U380_DW_IRQ_LLI_INVALID_ERR==(1U<<13) && reaped==1 && comp.status==U380_DW_COMP_LLI_ERR && comp.total_bytes==0;
  std::printf("lli macro=%u expected=8192 reaped=%d status=%u in_flight=%u ok=%d\n",U380_DW_IRQ_LLI_INVALID_ERR,reaped,comp.status,ctx.ch[0].in_flight,ok);
 }
 return ok?0:1;
}
