/* Example only: a custom three-byte frame [0xaa, value, 0xaa XOR value]. */
#define GW_PLUGIN_IMPLEMENTATION
#include "gw_plugin.h"
static int channel, used, latest;
static gw_u8 frame[3];
GW_EXPORT("gw_start") int gw_start(void)
{
    channel=gw_open("device");used=0;latest=-1;
    return channel>0?0:-1;
}
GW_EXPORT("gw_event") int gw_event(int event,int handle,int length)
{
    if(event==GW_CONNECTED && handle==channel){const gw_u8 request[]={0x55,0x01,0x54};return gw_send(handle,request,3)<0?-1:0;}
    if(event==GW_DATA && handle==channel)for(int i=0;i<length;i++) {
        if(!used && gw_input[i]!=0xaa)continue;
        frame[used++]=gw_input[i];
        if(used==3){used=0;if((gw_u8)(frame[0]^frame[1])!=frame[2])continue;
            latest=frame[1];char json[]={ '{','"','v','a','l','u','e','"',':',0,0,0,0,0 };
            unsigned n=9;if(latest>=100)json[n++]=(char)('0'+latest/100);
            if(latest>=10)json[n++]=(char)('0'+latest/10%10);
            json[n++]=(char)('0'+latest%10);json[n++]='}';json[n]=0;gw_publish(json);}
    }
    if(event==GW_CLOSED && handle==channel){channel=0;gw_after(1000);}
    if(event==GW_TIMER && !channel){channel=gw_open("device");if(channel<0){channel=0;gw_after(2000);}}
    return 0;
}
GW_EXPORT("gw_call") int gw_call(int length)
{
    (void)length;return gw_reply(latest<0?"{\"hasData\":false}":"{\"hasData\":true}");
}
GW_EXPORT("gw_stop") int gw_stop(void){return 0;}
