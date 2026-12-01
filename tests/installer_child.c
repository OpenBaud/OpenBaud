/* ELF app-server fixture: never contacts a model or system service. */
#include "gw.h"
int main(void)
{
    char *line=NULL;size_t capacity=0;
    while(getline(&line,&capacity,stdin)>0){
        cJSON *j=cJSON_Parse(line),*id=cJSON_GetObjectItem(j,"id");
        if(cJSON_IsNumber(id)){
            printf("{\"id\":%.0f,\"result\":{\"userAgent\":\"codex_cli_rs/1.0.0\",\"data\":[]}}\n",id->valuedouble);fflush(stdout);
        }cJSON_Delete(j);
    }free(line);return 0;
}
