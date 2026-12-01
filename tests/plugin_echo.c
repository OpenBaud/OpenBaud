#define GW_PLUGIN_IMPLEMENTATION
#include "gw_plugin.h"
static int connection;
GW_EXPORT("gw_start") int gw_start(void){connection=gw_open("device");return connection<0?connection:0;}
GW_EXPORT("gw_event") int gw_event(int type,int channel,int length)
{
    if(type==GW_CONNECTED)return gw_send(channel,"hello",5)<0?-1:0;
    if(type==GW_DATA){for(int i=0;i<length;i++)if(gw_input[i]>='a'&&gw_input[i]<='z')gw_input[i]-=32;
        return gw_send(channel,gw_input,(unsigned)length)<0?-1:0;}
    return 0;
}
GW_EXPORT("gw_call") int gw_call(int length){(void)length;gw_reply("{\"ok\":true}");return 0;}
GW_EXPORT("gw_stop") int gw_stop(void){return 0;}
