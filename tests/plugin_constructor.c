#define GW_PLUGIN_IMPLEMENTATION
#include "gw_plugin.h"
GW_EXPORT("__post_instantiate") void constructor(void){volatile unsigned n=0;for(;;)n++;}
GW_EXPORT("gw_start") int gw_start(void){return 0;}
GW_EXPORT("gw_event") int gw_event(int event,int channel,int length){(void)event;(void)channel;(void)length;return 0;}
GW_EXPORT("gw_call") int gw_call(int length){(void)length;return 0;}
GW_EXPORT("gw_stop") int gw_stop(void){return 0;}
