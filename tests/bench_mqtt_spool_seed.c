#include "plugin_spool.h"
#include <stdlib.h>
#include <string.h>
int main(int argc,char **argv)
{
    if(argc!=3&&(argc!=4||strcmp(argv[3],"retain"))) return 2;
    plugin_spool *s=plugin_spool_open(argv[1],8u<<20); if(!s) return 3;
    const char *topic="bench/data",*payload="{\"value\":123,\"device\":\"bench\"}";
    plugin_spool_message m={1,1,argc==4,topic,strlen(topic),(const uint8_t *)payload,strlen(payload)};
    for(int i=0;i<atoi(argv[2]);i++) if(plugin_spool_append(s,&m,1000)!=1) return 4;
    plugin_spool_close(s);return 0;
}
