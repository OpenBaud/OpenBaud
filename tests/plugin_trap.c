#define GW_PLUGIN_IMPLEMENTATION
#include "gw_plugin.h"
GW_EXPORT("gw_start") int gw_start(void){return 0;}
GW_EXPORT("gw_event") int gw_event(int a,int b,int c){(void)a;(void)b;(void)c;return 0;}
static volatile unsigned spin;
GW_EXPORT("gw_call") int gw_call(int n){(void)n;for(;;)spin++;}
GW_EXPORT("gw_stop") int gw_stop(void){return 0;}
