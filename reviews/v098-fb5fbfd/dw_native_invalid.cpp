#include "models/dw_axi_dmac_tlm.hpp"
#include <tlm_utils/simple_target_socket.h>
#include <tlm_utils/simple_initiator_socket.h>
#include <array>
#include <iostream>
struct Mem:sc_core::sc_module{
 tlm_utils::simple_target_socket<Mem> sock;std::array<uint8_t,65536> data{};
 Mem(sc_core::sc_module_name n):sc_module(n),sock("sock"){sock.register_b_transport(this,&Mem::bt);}
 void bt(tlm::tlm_generic_payload& p,sc_core::sc_time& d){
  if(p.get_address()+p.get_data_length()>data.size()){p.set_response_status(tlm::TLM_ADDRESS_ERROR_RESPONSE);return;}
  wait(d);d=sc_core::SC_ZERO_TIME;wait(sc_core::sc_time(1000,sc_core::SC_NS));
  if(p.is_write())std::memcpy(data.data()+p.get_address(),p.get_data_ptr(),p.get_data_length());else std::memcpy(p.get_data_ptr(),data.data()+p.get_address(),p.get_data_length());
  p.set_response_status(tlm::TLM_OK_RESPONSE);
 }
};
struct Test:sc_core::sc_module{
 tlm_utils::simple_initiator_socket<Test> cfg;Mem& m;std::string mode;bool ok=false;
 SC_HAS_PROCESS(Test);
 Test(sc_core::sc_module_name n,Mem& mm,std::string s):sc_module(n),cfg("cfg"),m(mm),mode(s){SC_THREAD(run);}
 uint32_t reg(uint32_t off,uint32_t val=0,bool wr=true){tlm::tlm_generic_payload p;sc_core::sc_time d=sc_core::SC_ZERO_TIME;p.set_address(off);p.set_command(wr?tlm::TLM_WRITE_COMMAND:tlm::TLM_READ_COMMAND);p.set_data_ptr((uint8_t*)&val);p.set_data_length(4);p.set_streaming_width(4);cfg->b_transport(p,d);wait(d);return val;}
 void run(){
  std::fill(m.data.begin()+0x3000,m.data.begin()+0x3100,0x5a);
  std::fill(m.data.begin()+0x4000,m.data.begin()+0x4100,0xcc);
  auto base=U380_DW_CHAN_BASE(0);
  reg(U380_DW_REG_CFG,U380_DW_CFG_DMAC_EN);
  reg(base+U380_DW_CH_SAR_L,0x3000);reg(base+U380_DW_CH_DAR_L,0x4000);reg(base+U380_DW_CH_BLOCK_TS,255);
  reg(base+U380_DW_CH_INTSTATUS_ENA,U380_DW_IRQ_ALL);
  if(mode=="invalid"){
   u380_dw_lli_t lli{};lli.sar_l=0x3000;lli.dar_l=0x4000;lli.block_ts=255;lli.ctl_h=U380_DW_CTL_H_LLI_LAST;
   std::memcpy(m.data.data()+0x1000,&lli,64);
   reg(base+U380_DW_CH_CFG_L,(U380_DW_MBLK_LLI<<U380_DW_CFG_L_SRC_MBLK_POS)|(U380_DW_MBLK_LLI<<U380_DW_CFG_L_DST_MBLK_POS));
   reg(base+U380_DW_CH_LLP_L,0x1000);
  }
  reg(U380_DW_REG_CHEN_L,1|(1<<8));wait(sc_core::sc_time(100,sc_core::SC_NS));
  if(mode=="reset")reg(U380_DW_REG_RESET,1);
  if(mode=="disable"||mode=="abort")reg(U380_DW_REG_CHEN_L,1<<8);
  if(mode=="abort")reg(U380_DW_REG_CHABORT_L,1|(1<<8));
  uint32_t chen=reg(U380_DW_REG_CHEN_L,0,false);
  unsigned before=0;for(unsigned i=0;i<256;++i)before+=m.data[0x4000+i]!=0xcc;
  wait(sc_core::sc_time(6000,sc_core::SC_NS));
  unsigned after=0;for(unsigned i=0;i<256;++i)after+=m.data[0x4000+i]!=0xcc;
  auto status=reg(base+U380_DW_CH_INTSTATUS,0,false);
  if(mode=="invalid")ok=(status&(1U<<13)) && !(status&((1U<<14)|U380_DW_IRQ_DMA_TRF));
  else if(mode=="abort")ok=after==0;
  else ok=!(chen==0&&after>before);
  std::cout<<"mode="<<mode<<" chen_at_return="<<chen<<" changed_before="<<before<<" changed_after="<<after<<" intstatus="<<status<<" ok="<<ok<<"\n";sc_core::sc_stop();
 }
};
int sc_main(int argc,char**argv){Mem m("mem");u380::DwAxiDmacTlm q("q");sc_core::sc_signal<bool> irq;q.irq_done(irq);q.axi_sock.bind(m.sock);Test t("t",m,argc>1?argv[1]:"reset");t.cfg.bind(q.cfg_sock);sc_core::sc_start();return t.ok?0:1;}
