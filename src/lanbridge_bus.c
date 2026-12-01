/* NetworkManager ownership/DHCP and resolved DNS use the existing sd-bus ABI.
 * One outstanding asynchronous call; no helper processes or waiting for replies. */
#include "lanbridge_bus.h"
#include "lanbridge_config.h"
#include "recovery.h"
#include "systemd/sd-bus.h"
#include <sys/random.h>
#include <limits.h>

#define NM "org.freedesktop.NetworkManager"
#define NP "/org/freedesktop/NetworkManager"
#define PROP "org.freedesktop.DBus.Properties"
#define DEV NM ".Device"
#define CON NM ".Settings.Connection"
#define SETTINGS NM ".Settings"
#define SP NP "/Settings"
#define ACTIVE NM ".Connection.Active"
enum { DONE, RESOLVE, PORT_DEVICE, PORT_MANAGED, PORT_SET, DHCP_VALIDATE, DHCP_DEVICE,
       DHCP_CREATE, DHCP_STATE, DHCP_STOP, DHCP_DELETE, DHCP_LOOKUP, DHCP_MANAGED,
       DHCP_MANAGE, DHCP_ACTIVE, DHCP_ACTIVE_CHECK, DHCP_ACTIVATE, DHCP_RECHECK };
enum { BUS_TIMEOUT_MS = 6000 };
static struct {
    char root[480], iface[16], device[192], connection[192], active[192], uuid[40], boot[64];
    sd_bus *bus; sd_bus_slot *slot;
    int phase, error, claim, dhcp, desired, dhcp_rechecked;
    unsigned index;
    long long deadline, poll_at;
    struct in_addr address;
    cJSON *ports, *lease;
} b;
static int reply(sd_bus_message *,void *,sd_bus_error *);
static const char *str(const cJSON *o,const char *key)
{
    const cJSON *v=cJSON_GetObjectItemCaseSensitive(o,key); return cJSON_IsString(v)?v->valuestring:"";
}
static int valid_boot(const cJSON *o)
{
    const char *value=str(o,"bootId"); size_t size=strlen(value);
    return size && size<64 && strspn(value,"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_")==size;
}
static int valid_uuid(const char *value)
{
    if (strlen(value)!=36) return 0;
    for (unsigned i=0;i<36;i++) {
        if (i==8 || i==13 || i==18 || i==23) { if (value[i]!='-') return 0; }
        else if (!strchr("0123456789abcdef",value[i])) return 0;
    }
    return 1;
}
static void cp(char *out,size_t size,const char *in) { snprintf(out,size,"%s",in?in:""); }
static void path(char out[560],const char *name) { snprintf(out,560,"%s/%s",b.root,name); }
static int stop(int error)
{
    b.slot=sd_bus_slot_unref(b.slot); b.error=error>0?error:EIO; b.phase=DONE; return -b.error;
}
static int load(const char *name,cJSON **out)
{
    char filename[560]; path(filename,name); errno=0; char *text=setup_read_file(filename,4096);
    if (!text) { if (errno==ENOENT) { *out=NULL; return 0; } return -1; }
    *out=gw_json_parse(text,strlen(text)); free(text);
    if (!cJSON_IsObject(*out)) { cJSON_Delete(*out); *out=NULL; return -1; }
    return 0;
}
static int save(const char *name,cJSON *o)
{
    char filename[560]; path(filename,name);
    if (!o) return unlink(filename) && errno!=ENOENT ? -1:0;
    char *text=cJSON_PrintUnformatted(o); int bad=!text || setup_write_file(filename,text,strlen(text),0600);
    free(text); return bad?-1:0;
}
static int open_bus(void)
{
    if (b.bus) return 0;
    const char *address=getenv("GW_LANBRIDGE_BUS_ADDRESS");
    if (!address || !*address) address=getenv("GW_DBUS_ADDRESS");
    if (!address || !*address) address="unix:path=/run/dbus/system_bus_socket";
    int r=sd_bus_new(&b.bus);
    if (r>=0) r=sd_bus_set_address(b.bus,address);
    if (r>=0) r=sd_bus_set_bus_client(b.bus,1);
    if (r>=0) r=sd_bus_start(b.bus);
    if (r<0) b.bus=sd_bus_unref(b.bus);
    return r;
}
static int call(const char *dest,const char *object,const char *interface,const char *method,const char *signature,...)
{
    sd_bus_message *m=NULL; int r=open_bus();
    if (r>=0) r=sd_bus_message_new_method_call(b.bus,&m,dest,object,interface,method);
    va_list args; va_start(args,signature);
    if (r>=0 && signature) r=sd_bus_message_appendv(m,signature,args);
    va_end(args);
    if (r>=0) r=sd_bus_call_async(b.bus,&b.slot,m,reply,NULL,BUS_TIMEOUT_MS*1000);
    sd_bus_message_unref(m); return r;
}
static int next(int phase,const char *object,const char *interface,const char *method,const char *signature,...)
{
    sd_bus_message *m=NULL; int r=open_bus();
    if (r>=0) r=sd_bus_message_new_method_call(b.bus,&m,NM,object,interface,method);
    va_list args; va_start(args,signature);
    if (r>=0 && signature) r=sd_bus_message_appendv(m,signature,args);
    va_end(args);
    b.phase=phase;
    if (r>=0) r=sd_bus_call_async(b.bus,&b.slot,m,reply,NULL,BUS_TIMEOUT_MS*1000);
    sd_bus_message_unref(m); return r;
}
static int set_managed(void)
{
    sd_bus_message *m=NULL; int r=sd_bus_message_new_method_call(b.bus,&m,NM,b.device,PROP,"Set");
    if (r>=0) r=sd_bus_message_append(m,"ss",DEV,"Managed");
    if (r>=0) r=sd_bus_message_open_container(m,'v',"b");
    if (r>=0) r=sd_bus_message_append(m,"b",b.desired);
    if (r>=0) r=sd_bus_message_close_container(m);
    b.phase=PORT_SET;
    if (r>=0) r=sd_bus_call_async(b.bus,&b.slot,m,reply,NULL,BUS_TIMEOUT_MS*1000);
    sd_bus_message_unref(m); return r;
}
static int entry(sd_bus_message *m,const char *name,const char *type,...)
{
    int r=sd_bus_message_open_container(m,'e',"sv");
    if (r>=0) r=sd_bus_message_append(m,"s",name);
    if (r>=0) r=sd_bus_message_open_container(m,'v',type);
    va_list args; va_start(args,type); if (r>=0) r=sd_bus_message_appendv(m,type,args); va_end(args);
    if (r>=0) r=sd_bus_message_close_container(m);
    if (r>=0) r=sd_bus_message_close_container(m);
    return r;
}
static int section(sd_bus_message *m,const char *name)
{
    int r=sd_bus_message_open_container(m,'e',"sa{sv}");
    if (r>=0) r=sd_bus_message_append(m,"s",name);
    if (r>=0) r=sd_bus_message_open_container(m,'a',"{sv}");
    return r;
}
static int end_section(sd_bus_message *m)
{
    int r=sd_bus_message_close_container(m); if (r>=0) r=sd_bus_message_close_container(m); return r;
}
static void make_uuid(void)
{
    unsigned char bytes[16];
    if (getrandom(bytes,sizeof(bytes),0)!=(ssize_t)sizeof(bytes)) { b.uuid[0]=0; return; }
    bytes[6]=(bytes[6]&15)|64; bytes[8]=(bytes[8]&63)|128;
    snprintf(b.uuid,sizeof(b.uuid),"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        bytes[0],bytes[1],bytes[2],bytes[3],bytes[4],bytes[5],bytes[6],bytes[7],bytes[8],bytes[9],bytes[10],bytes[11],bytes[12],bytes[13],bytes[14],bytes[15]);
}
#define TRY(x) do { if ((r=(x))<0) goto done; } while(0)
static int dhcp_create(void)
{
    sd_bus_message *m=NULL; int r;
    TRY(sd_bus_message_new_method_call(b.bus,&m,NM,SP,SETTINGS,"AddConnectionUnsaved"));
    TRY(sd_bus_message_open_container(m,'a',"{sa{sv}}"));
    TRY(section(m,"connection")); TRY(entry(m,"id","s","gw-lanbridge-dhcp"));
    TRY(entry(m,"uuid","s",b.uuid)); TRY(entry(m,"type","s","bridge"));
    TRY(entry(m,"interface-name","s","br0")); TRY(entry(m,"autoconnect","b",0)); TRY(end_section(m));
    TRY(section(m,"bridge")); TRY(entry(m,"stp","b",0)); TRY(end_section(m));
    TRY(section(m,"ipv4")); TRY(entry(m,"method","s","auto")); TRY(entry(m,"may-fail","b",0));
    TRY(entry(m,"never-default","b",1)); TRY(entry(m,"ignore-auto-routes","b",1)); TRY(entry(m,"ignore-auto-dns","b",1));
    TRY(entry(m,"route-metric","x",(int64_t)4000)); TRY(entry(m,"dhcp-timeout","i",20)); TRY(end_section(m));
    TRY(section(m,"ipv6")); TRY(entry(m,"method","s","disabled")); TRY(end_section(m));
    TRY(sd_bus_message_close_container(m));
    b.phase=DHCP_CREATE; TRY(sd_bus_call_async(b.bus,&b.slot,m,reply,NULL,BUS_TIMEOUT_MS*1000));
done: sd_bus_message_unref(m); return r;
}
#undef TRY
static int remove_port(void)
{
    cJSON_DeleteItemFromObjectCaseSensitive(b.ports,b.iface);
    return save("gw-native-ports.json",cJSON_GetArraySize(b.ports)?b.ports:NULL);
}
/* Persist the UUID before any NM mutation. Every retry discovers objects by UUID,
 * never by a saved object path (NM can reuse paths after restarting). Profiles
 * are memory-only, autoconnect=false and created separately from activation. */
static int lease_save(void)
{
    cJSON_Delete(b.lease); b.lease=cJSON_CreateObject();
    cJSON_AddStringToObject(b.lease,"uuid",b.uuid); cJSON_AddStringToObject(b.lease,"bootId",b.boot);
    return save("gw-native-dhcp.json",b.lease);
}
static int dhcp_begin(void)
{
    b.connection[0]=b.active[0]=b.device[0]=0;
    if (b.lease) {
        cp(b.uuid,sizeof(b.uuid),str(b.lease,"uuid"));
        if (!valid_uuid(b.uuid)) return -EPROTO;
    } else {
        if (!b.dhcp) { b.phase=DONE; return 0; }
        make_uuid(); if (!*b.uuid || lease_save()) return -EIO;
    }
    return next(DHCP_LOOKUP,SP,SETTINGS,"GetConnectionByUuid","s",b.uuid);
}
static int profile_check(sd_bus_message *m)
{
    /* Check safety-critical settings as well as identity before activate/delete. */
    struct field { const char *section,*name,*type,*text; int boolean; } fields[]={
        {"connection","uuid","s",b.uuid,0},{"connection","id","s","gw-lanbridge-dhcp",0},
        {"connection","interface-name","s","br0",0},{"connection","type","s","bridge",0},
        {"connection","autoconnect","b",NULL,0},{"bridge","stp","b",NULL,0},
        {"ipv4","method","s","auto",0},{"ipv4","never-default","b",NULL,1},
        {"ipv4","ignore-auto-routes","b",NULL,1},{"ipv4","ignore-auto-dns","b",NULL,1},
        {"ipv6","method","s","disabled",0}};
    unsigned seen=0; int r;
    if (sd_bus_message_enter_container(m,'a',"{sa{sv}}")<=0) return -EPROTO;
    while ((r=sd_bus_message_enter_container(m,'e',"sa{sv}"))>0) {
        const char *section;
        if (sd_bus_message_read(m,"s",&section)<=0 || sd_bus_message_enter_container(m,'a',"{sv}")<=0) return -EPROTO;
        while ((r=sd_bus_message_enter_container(m,'e',"sv"))>0) {
            const char *key; if (sd_bus_message_read(m,"s",&key)<=0) return -EPROTO;
            unsigned i; for (i=0;i<sizeof(fields)/sizeof(fields[0]);i++)
                if (!strcmp(fields[i].section,section) && !strcmp(fields[i].name,key)) break;
            if (i==sizeof(fields)/sizeof(fields[0])) { if (sd_bus_message_skip(m,"v")<0) return -EPROTO; }
            else {
                if (seen&(1U<<i) || sd_bus_message_enter_container(m,'v',fields[i].type)<=0) return -EPROTO;
                seen|=1U<<i;
                if (*fields[i].type=='s') {
                    const char *text; if (sd_bus_message_read(m,"s",&text)<=0 || strcmp(text,fields[i].text)) return -ESTALE;
                } else {
                    int value; if (sd_bus_message_read(m,"b",&value)<=0 || value!=fields[i].boolean) return -ESTALE;
                }
                if (sd_bus_message_exit_container(m)<0) return -EPROTO;
            }
            if (sd_bus_message_exit_container(m)<0) return -EPROTO;
        }
        if (r<0 || sd_bus_message_exit_container(m)<0 || sd_bus_message_exit_container(m)<0) return -EPROTO;
    }
    return r<0 || seen!=((1U<<(sizeof(fields)/sizeof(fields[0])))-1)?-EPROTO:0;
}
static int dhcp_cleanup_done(void)
{
    if (save("gw-native-dhcp.json",NULL)) return -EIO;
    b.phase=DONE; return 0;
}
static int dhcp_absent(void)
{
    if (b.dhcp_rechecked) return dhcp_cleanup_done();
    /* A timed-out AddConnectionUnsaved may still be completing. Check again
     * for the same UUID and an idle/missing device before retiring its receipt. */
    b.phase=DHCP_RECHECK;
    b.poll_at=gw_now_ms()+BUS_TIMEOUT_MS;
    return 0;
}
static int no_active(void)
{
    if (b.dhcp==2) return -ENETDOWN;
    if (!b.dhcp && !*b.connection) return dhcp_absent();
    if (!b.dhcp) return next(DHCP_DELETE,b.connection,CON,"Delete",NULL);
    return next(DHCP_MANAGED,b.device,PROP,"Get","ss",DEV,"Managed");
}
static int activate(void)
{
    return next(DHCP_ACTIVATE,NP,NM,"ActivateConnection","ooo",b.connection,b.device,"/");
}
static int active_check(sd_bus_message *m)
{
    unsigned seen=0,state=0; int r;
    if (sd_bus_message_enter_container(m,'a',"{sv}")<=0) return -EPROTO;
    while ((r=sd_bus_message_enter_container(m,'e',"sv"))>0) {
        const char *key,*text; if (sd_bus_message_read(m,"s",&key)<=0) return -EPROTO;
        if (!strcmp(key,"Uuid") || !strcmp(key,"Connection")) {
            int uuid=!strcmp(key,"Uuid"); unsigned bit=uuid?1:2;
            if (seen&bit || sd_bus_message_enter_container(m,'v',uuid?"s":"o")<=0 ||
                sd_bus_message_read(m,uuid?"s":"o",&text)<=0) return -EPROTO;
            if (strcmp(text,uuid?b.uuid:b.connection)) return -ESTALE;
            seen|=bit;
            if (sd_bus_message_exit_container(m)<0) return -EPROTO;
        } else if (!strcmp(key,"State")) {
            if (seen&4 || sd_bus_message_enter_container(m,'v',"u")<=0 || sd_bus_message_read(m,"u",&state)<=0) return -EPROTO;
            seen|=4; if (sd_bus_message_exit_container(m)<0) return -EPROTO;
        } else if (sd_bus_message_skip(m,"v")<0) return -EPROTO;
        if (sd_bus_message_exit_container(m)<0) return -EPROTO;
    }
    if (r<0 || seen!=7) return -EPROTO;
    if (b.dhcp==2) { if (state!=2) return -ENETDOWN; b.phase=DONE; return 0; }
    if (!b.dhcp) return state==4?next(DHCP_DELETE,b.connection,CON,"Delete",NULL):
        next(DHCP_STOP,NP,NM,"DeactivateConnection","o",b.active);
    if (state==2) { b.phase=DONE; return 0; }
    if (state==1) { b.phase=DHCP_STATE; b.poll_at=gw_now_ms()+200; return 0; }
    return no_active();
}
static int reply(sd_bus_message *m,void *userdata,sd_bus_error *ret_error)
{
    (void)userdata; (void)ret_error; b.slot=sd_bus_slot_unref(b.slot);
    if (sd_bus_message_is_method_error(m,NULL)) {
        if (b.phase==DHCP_LOOKUP &&
            (sd_bus_message_is_method_error(m,NM ".Settings.InvalidConnection") ||
             sd_bus_message_is_method_error(m,NM ".Settings.ConnectionNotFound"))) {
            if (b.dhcp==2) { stop(ENETDOWN); return 1; }
            int r=b.dhcp?dhcp_create():next(DHCP_DEVICE,NP,NM,"GetDeviceByIpIface","s","br0");
            if (r<0) stop(-r);
            return 1;
        }
        if (b.phase==DHCP_DEVICE && !b.dhcp &&
            sd_bus_message_is_method_error(m,NM ".UnknownDevice")) {
            int r=*b.connection?next(DHCP_DELETE,b.connection,CON,"Delete",NULL):dhcp_absent();
            if (r<0) stop(-r);
            return 1;
        }
        stop(sd_bus_message_get_errno(m)); return 1;
    }
    int r=0;
    if (b.phase==RESOLVE) {
        if (sd_bus_message_enter_container(m,'a',"(iiay)")<=0) r=-EPROTO;
        else {
            int found=0,count=0;
            while ((r=sd_bus_message_enter_container(m,'r',"iiay"))>0) {
                int iface,family; const void *data; size_t size;
                if (++count>32 || sd_bus_message_read(m,"ii",&iface,&family)<=0 ||
                    sd_bus_message_read_array(m,'y',&data,&size)<0) { r=-EPROTO; break; }
                if (!found && family==AF_INET && size==4) { memcpy(&b.address,data,4); found=1; }
                if (sd_bus_message_exit_container(m)<0) { r=-EPROTO; break; }
            }
            if (r>=0 && !found) r=-EHOSTUNREACH;
        }
        if (r>=0) b.phase=DONE;
    } else if (b.phase==PORT_DEVICE) {
        const char *object=NULL;
        if (sd_bus_message_read(m,"o",&object)<=0 || strlen(object)>=sizeof(b.device)) r=-EPROTO;
        else {
            cp(b.device,sizeof(b.device),object);
            r=next(PORT_MANAGED,b.device,PROP,"Get","ss",DEV,"Managed");
        }
    } else if (b.phase==PORT_MANAGED) {
        int managed;
        if (sd_bus_message_enter_container(m,'v',"b")<=0 || sd_bus_message_read(m,"b",&managed)<=0) r=-EPROTO;
        else {
            cJSON *saved=cJSON_GetObjectItemCaseSensitive(b.ports,b.iface);
            if (b.claim && !saved) {
                saved=cJSON_CreateObject(); cJSON_AddBoolToObject(saved,"managed",managed);
                cJSON_AddNumberToObject(saved,"index",b.index); cJSON_AddStringToObject(saved,"bootId",b.boot);
                cJSON_AddItemToObject(b.ports,b.iface,saved);
                if (save("gw-native-ports.json",b.ports)) r=-EIO;
            }
            if (r>=0) {
                const cJSON *original=cJSON_GetObjectItemCaseSensitive(saved,"managed");
                if (!cJSON_IsBool(original)) r=-EPROTO;
                else { b.desired=b.claim?0:cJSON_IsTrue(original); r=set_managed(); }
            }
        }
    } else if (b.phase==PORT_SET) {
        if (!b.claim && remove_port()) r=-EIO;
        if (r>=0) b.phase=DONE;
    } else if (b.phase==DHCP_LOOKUP || b.phase==DHCP_CREATE) {
        const char *object;
        if (sd_bus_message_read(m,"o",&object)<=0 || strlen(object)>=sizeof(b.connection) ||
            strncmp(object,SP "/",sizeof(SP "/")-1)) r=-EPROTO;
        else {
            cp(b.connection,sizeof(b.connection),object);
            r=next(DHCP_VALIDATE,b.connection,CON,"GetSettings",NULL);
        }
    } else if (b.phase==DHCP_VALIDATE) {
        r=profile_check(m);
        if (r>=0) r=next(DHCP_DEVICE,NP,NM,"GetDeviceByIpIface","s","br0");
    } else if (b.phase==DHCP_DEVICE) {
        const char *object;
        if (sd_bus_message_read(m,"o",&object)<=0 || strlen(object)>=sizeof(b.device)) r=-EPROTO;
        else {
            cp(b.device,sizeof(b.device),object);
            r=next(DHCP_ACTIVE,b.device,PROP,"Get","ss",DEV,"ActiveConnection");
        }
    } else if (b.phase==DHCP_ACTIVE) {
        const char *object;
        if (sd_bus_message_enter_container(m,'v',"o")<=0 || sd_bus_message_read(m,"o",&object)<=0 || strlen(object)>=sizeof(b.active)) r=-EPROTO;
        else if (!strcmp(object,"/")) r=no_active();
        else {
            cp(b.active,sizeof(b.active),object);
            r=next(DHCP_ACTIVE_CHECK,b.active,PROP,"GetAll","s",ACTIVE);
        }
    } else if (b.phase==DHCP_ACTIVE_CHECK) r=active_check(m);
    else if (b.phase==DHCP_MANAGED) {
        int managed;
        if (sd_bus_message_enter_container(m,'v',"b")<=0 || sd_bus_message_read(m,"b",&managed)<=0) r=-EPROTO;
        else if (managed) r=activate();
        else { b.desired=1; r=set_managed(); b.phase=DHCP_MANAGE; }
    } else if (b.phase==DHCP_MANAGE) r=activate();
    else if (b.phase==DHCP_ACTIVATE) {
        const char *object;
        if (sd_bus_message_read(m,"o",&object)<=0 || strlen(object)>=sizeof(b.active)) r=-EPROTO;
        else { cp(b.active,sizeof(b.active),object); r=next(DHCP_ACTIVE_CHECK,b.active,PROP,"GetAll","s",ACTIVE); }
    } else if (b.phase==DHCP_STATE) {
        unsigned state;
        if (sd_bus_message_enter_container(m,'v',"u")<=0 || sd_bus_message_read(m,"u",&state)<=0) r=-EPROTO;
        else if (state==2) b.phase=DONE;
        else if (state==1) b.poll_at=gw_now_ms()+200;
        else r=-ENETDOWN;
    } else if (b.phase==DHCP_STOP) r=next(DHCP_DELETE,b.connection,CON,"Delete",NULL);
    else if (b.phase==DHCP_DELETE) r=dhcp_cleanup_done();
    if (r<0) stop(-r);
    return 1;
}
static int begin(void)
{
    if (b.phase!=DONE) return -EBUSY;
    b.error=0; b.poll_at=0; b.deadline=gw_now_ms()+30000;
    b.slot=sd_bus_slot_unref(b.slot); cJSON_Delete(b.ports); b.ports=NULL; cJSON_Delete(b.lease); b.lease=NULL;
    return lb_boot_id(b.boot)?-EIO:0;
}
int lb_bus_init(const char *root)
{
    if (strlen(root)>=sizeof(b.root)) return -1;
    cp(b.root,sizeof(b.root),root); return 0;
}
void lb_bus_close(void)
{
    b.slot=sd_bus_slot_unref(b.slot); b.bus=sd_bus_unref(b.bus);
    cJSON_Delete(b.ports); b.ports=NULL; cJSON_Delete(b.lease); b.lease=NULL; b.phase=DONE;
}
int lb_bus_resolve(const char *host)
{
    int r=begin(); if (r<0) return r;
    b.phase=RESOLVE;
    r=call("org.freedesktop.resolve1","/org/freedesktop/resolve1","org.freedesktop.resolve1.Manager",
           "ResolveHostname","isit",0,host,AF_INET,(uint64_t)0);
    return r<0?stop(-r):0;
}
struct in_addr lb_bus_address(void) { return b.address; }
int lb_bus_port(const char *iface,unsigned index,int claim)
{
    int r=begin(); if (r<0) return r;
    if (!*iface || strlen(iface)>=sizeof(b.iface) || !index) return claim?-ENODEV:0;
    cp(b.iface,sizeof(b.iface),iface); b.claim=claim; b.index=index;
    if (load("gw-native-ports.json",&b.ports)) return -EPROTO;
    if (!b.ports) b.ports=cJSON_CreateObject();
    const cJSON *saved=cJSON_GetObjectItemCaseSensitive(b.ports,b.iface);
    if (saved) {
        const cJSON *index_value=cJSON_GetObjectItemCaseSensitive(saved,"index");
        if (!cJSON_IsObject(saved) || cJSON_GetArraySize(saved)!=3 || !valid_boot(saved) ||
            !cJSON_IsBool(cJSON_GetObjectItemCaseSensitive(saved,"managed")) || !cJSON_IsNumber(index_value) ||
            index_value->valuedouble<1 || index_value->valuedouble>INT_MAX || index_value->valuedouble!=index_value->valueint) return -EPROTO;
    }
    if (saved && strcmp(str(saved,"bootId"),b.boot)) {
        if (remove_port()) return -EIO;
        saved=NULL;
    }
    if (saved) {
        const cJSON *old_index=cJSON_GetObjectItemCaseSensitive(saved,"index");
        if (!cJSON_IsNumber(old_index) || old_index->valuedouble!=index) return -ESTALE;
    } else if (!claim) return 0;
    r=next(PORT_DEVICE,NP,NM,"GetDeviceByIpIface","s",iface); return r<0?stop(-r):0;
}
int lb_bus_dhcp(int enable)
{
    int r=begin(); if (r<0) return r; b.dhcp=enable; b.dhcp_rechecked=0;
    if (load("gw-native-dhcp.json",&b.lease)) return -EPROTO;
    if (b.lease && (cJSON_GetArraySize(b.lease)!=2 || !valid_boot(b.lease) || !valid_uuid(str(b.lease,"uuid")))) return -EPROTO;
    if (b.lease && strcmp(str(b.lease,"bootId"),b.boot)) {
        if (enable==2) return -ENODATA;
        if (save("gw-native-dhcp.json",NULL)) return -EIO;
        cJSON_Delete(b.lease); b.lease=NULL;
    }
    if (enable==2 && !b.lease) return -ENODATA;
    if (!enable && !b.lease) return 0;
    r=dhcp_begin(); return r<0?stop(-r):0;
}
int lb_bus_step(void)
{
    if (b.phase==DONE) return b.error?-b.error:1;
    if (gw_now_ms()>=b.deadline) return stop(ETIMEDOUT);
    if (b.poll_at && gw_now_ms()>=b.poll_at) {
        b.poll_at=0;
        int r;
        if (b.phase==DHCP_RECHECK) {
            b.dhcp_rechecked=1;
            r=next(DHCP_LOOKUP,SP,SETTINGS,"GetConnectionByUuid","s",b.uuid);
        } else r=next(DHCP_ACTIVE_CHECK,b.active,PROP,"GetAll","s",ACTIVE);
        if (r<0) return stop(-r);
    }
    for (int i=0;i<8;i++) {
        int r=sd_bus_process(b.bus,NULL);
        if (r<0) { b.bus=sd_bus_unref(b.bus); return stop(-r); }
        if (!r || b.phase==DONE) break;
    }
    return b.phase==DONE?(b.error?-b.error:1):0;
}
