#include "models/cmd_rsp_dma1_tlm.hpp"
#include <tlm_utils/simple_target_socket.h>
#include <tlm_utils/simple_initiator_socket.h>
#include <array>
#include <iostream>
struct Memory:sc_core::sc_module{
 tlm_utils::simple_target_socket<Memory> sock;std::array<uint8_t,65536> data{};
 Memory(sc_core::sc_module_name n):sc_module(n),sock("sock"){sock.register_b_transport(this,&Memory::bt);}
 void bt(tlm::tlm_generic_payload& p,sc_core::sc_time& d){
  if(p.get_address()+p.get_data_length()>data.size()){p.set_response_status(tlm::TLM_ADDRESS_ERROR_RESPONSE);return;}
  wait(d);d=sc_core::SC_ZERO_TIME;
  wait(sc_core::sc_time((p.is_write()&&p.get_address()>=0x2000&&p.get_address()<0x2400)?1000:50,sc_core::SC_NS));
  if(p.is_write())std::memcpy(data.data()+p.get_address(),p.get_data_ptr(),p.get_data_length());
  else std::memcpy(p.get_data_ptr(),data.data()+p.get_address(),p.get_data_length());
  p.set_response_status(tlm::TLM_OK_RESPONSE);
 }
};
struct Test:sc_core::sc_module{
 tlm_utils::simple_initiator_socket<Test> cfg;Memory& m;bool ok=false;bool seed_test=false;
 SC_HAS_PROCESS(Test);
 Test(sc_core::sc_module_name n,Memory& mm,bool seed):sc_module(n),cfg("cfg"),m(mm),seed_test(seed){SC_THREAD(run);}
 uint32_t reg(uint32_t off,uint32_t val=0,bool wr=true){tlm::tlm_generic_payload p;sc_core::sc_time d=sc_core::SC_ZERO_TIME;p.set_address(off);p.set_command(wr?tlm::TLM_WRITE_COMMAND:tlm::TLM_READ_COMMAND);p.set_data_ptr((uint8_t*)&val);p.set_data_length(4);p.set_streaming_width(4);cfg->b_transport(p,d);wait(d);return val;}
 void run(){
  u380_cmd_desc_t c{};c.cookie=101;c.opcode=U380_CMD_OP_COPY;c.src_addr=0x3000;c.dst_addr=0x4000;c.length=32;c.queue_epoch=1;
  std::memcpy(m.data.data()+0x1000,&c,32);
  c.cookie=202;c.opcode=U380_CMD_OP_CSUM16;c.dst_addr=0;std::memcpy(m.data.data()+0x1020,&c,32);
  if(seed_test){c.cookie=303;c.opcode=U380_CMD_OP_CSUM16;c.src_addr=0x3000;c.dst_addr=0;c.length=2;c.param0=0xffffffffu;m.data[0x3000]=0xff;m.data[0x3001]=0xff;std::memcpy(m.data.data()+0x1000,&c,32);}
  reg(U380_CMDQ_REG_CMD_BASE,0x1000);reg(U380_CMDQ_REG_RSP_BASE,0x2000);reg(U380_CMDQ_REG_CMD_LOG2_DEPTH,5);reg(U380_CMDQ_REG_RSP_LOG2_DEPTH,5);reg(U380_CMDQ_REG_QUEUE_EPOCH,1);
  reg(U380_CMDQ_REG_CTRL,U380_CMDQ_CTRL_ENABLE);reg(U380_CMDQ_REG_CMD_PROD,seed_test?1:2);reg(U380_CMDQ_REG_DOORBELL,1);
  wait(sc_core::sc_time(10,sc_core::SC_US));
  u380_rsp_desc_t a{},b{};std::memcpy(&a,m.data.data()+0x2000,32);std::memcpy(&b,m.data.data()+0x2020,32);
  auto prod=reg(U380_CMDQ_REG_RSP_PROD,0,false);
  ok=seed_test?(prod==1&&a.cookie==303&&a.result0==0):(prod==2&&((a.cookie==101&&b.cookie==202)||(a.cookie==202&&b.cookie==101)));
  std::cout<<"rsp_prod="<<prod<<" slot0="<<a.cookie<<" slot1="<<b.cookie<<" result0="<<a.result0<<" ok="<<ok<<"\n";sc_core::sc_stop();
 }
};
int sc_main(int argc,char**){
 Memory mem("mem");u380::CmdRspDma1Tlm q("q",4);sc_core::sc_signal<bool> irq;q.irq_done(irq);q.axi_sock.bind(mem.sock);Test t("t",mem,argc>1);t.cfg.bind(q.cfg_sock);sc_core::sc_start();return t.ok?0:1;
}
