#include "u380_cmd_rsp_ssot.h"
#include <stdio.h>
int main(void){
 unsigned char data[2]={0xff,0xff};
 unsigned got=u380_cmdq_csum16_ref(data,2,0xffffffffu);
 unsigned long long sum=0xffffffffull+0xffffull;
 while(sum>>16)sum=(sum&0xffff)+(sum>>16);
 unsigned expected=(unsigned)(~sum)&0xffff;
 printf("seed=ffffffff data=ffff got=%04x expected=%04x\n",got,expected);
 return got==expected?0:1;
}
