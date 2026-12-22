/* Bounded, typed input schemas shared by forms, table editors and workflows.
 * The model describes controls; only the storage owner validates submissions. */
static int cards_input_id(const char *id)
{
    return cards_id(id,48)&&strcmp(id,"__proto__")&&strcmp(id,"prototype")&&strcmp(id,"constructor")&&strcmp(id,"password")&&strcmp(id,"privateKey")&&strcmp(id,"token")&&strcmp(id,"secret");
}
static int cards_optional_bool(const cJSON *o,const char *key)
{return !field(o,key)||cJSON_IsBool(field(o,key));}
static int cards_empty(const cJSON *v)
{return !v||cJSON_IsNull(v)||(cJSON_IsString(v)&&!*v->valuestring)||(cJSON_IsArray(v)&&!v->child);}
static const cJSON *cards_field(const cJSON *fields,const char *id)
{const cJSON *f;cJSON_ArrayForEach(f,fields)if(!strcmp(js(f,"id"),id))return f;return NULL;}
static cJSON *cards_options(const cJSON *f,const char *source,const cJSON *snapshot)
{
    cJSON *out=cJSON_CreateArray();const char *from=js(f,"optionsFrom");
    if(!*from){cJSON_Delete(out);return cJSON_Duplicate(field(f,"options"),1);}
    if(!strcmp(from,"instances")){
        const cJSON *in;cJSON_ArrayForEach(in,field(state,"instances")){
            if(!source_available(in))continue;
            cJSON *o=cJSON_CreateObject();text(o,"value",js(in,"id"));text(o,"label",*js(in,"name")?js(in,"name"):js(in,"id"));cJSON_AddItemToArray(out,o);
        }
    }else{
        const cJSON *in=find("instances",source);cJSON *points=in?source_points(in,snapshot):NULL;const cJSON *p;
        cJSON_ArrayForEach(p,points){cJSON *o=cJSON_CreateObject();char title[240];snprintf(title,sizeof(title),"%s · %s",js(p,"name"),js(p,"key"));text(o,"value",js(p,"key"));text(o,"label",title);cJSON_AddItemToArray(out,o);}cJSON_Delete(points);
    }
    return out;
}
static int cards_date(const char *s,int time_part)
{
    int y,m,d,h=0,n=0;size_t len=strlen(s);
    if(len!=(time_part?16u:10u)||s[4]!='-'||s[7]!='-'||(time_part&&(s[10]!='T'||s[13]!=':')))return 0;
    for(size_t i=0;i<len;i++)if(i!=4&&i!=7&&i!=10&&i!=13&&(s[i]<'0'||s[i]>'9'))return 0;
    if(sscanf(s,"%4d-%2d-%2d",&y,&m,&d)!=3||y<1||m<1||m>12)return 0;
    int days[]={31,28,31,30,31,30,31,31,30,31,30,31};if(!(y%4)&&(y%100||!(y%400)))days[1]=29;
    if(d<1||d>days[m-1])return 0;
    return !time_part||(sscanf(s+11,"%2d:%2d",&h,&n)==2&&h<24&&n<60);
}
static int cards_field_value(const cJSON *f,const cJSON *value,const cJSON *values,const cJSON *snapshot,int required)
{
    if(cards_empty(value))return !required;
    const char *type=js(f,"type");
    if(!strcmp(type,"switch"))return cJSON_IsBool(value);
    if(!strcmp(type,"number")){
        if(!cJSON_IsNumber(value)||!isfinite(value->valuedouble))return 0;
        double v=value->valuedouble;if(field(f,"min")&&v<field(f,"min")->valuedouble)return 0;if(field(f,"max")&&v>field(f,"max")->valuedouble)return 0;
        if(field(f,"step")){double units=(v-(field(f,"min")?field(f,"min")->valuedouble:0))/field(f,"step")->valuedouble;if(!isfinite(units)||fabs(units-round(units))>1e-7*fmax(1,fabs(units)))return 0;}return 1;
    }
    if(!strcmp(type,"select")||!strcmp(type,"multiselect")){
        int multi=!strcmp(type,"multiselect");if(multi?(!cJSON_IsArray(value)||cJSON_GetArraySize(value)>64):!cJSON_IsString(value))return 0;
        cJSON *options=cards_options(f,js(values,js(f,"sourceField")),snapshot);int valid=1;
        for(const cJSON *v=multi?value->child:value;v;v=multi?v->next:NULL){
            int found=0;const cJSON *o;if(!cJSON_IsString(v)||strlen(v->valuestring)>128){valid=0;break;}
            cJSON_ArrayForEach(o,options)if(!strcmp(js(o,"value"),v->valuestring))found=1;
            if(!found){valid=0;break;}
            if(multi)for(const cJSON *other=v->next;other;other=other->next)if(cJSON_IsString(other)&&!strcmp(v->valuestring,other->valuestring))valid=0;
        }cJSON_Delete(options);return valid;
    }
    if(!cJSON_IsString(value)||strlen(value->valuestring)>(field(f,"maxLength")?(size_t)field(f,"maxLength")->valueint:512u))return 0;
    if(!strcmp(type,"date"))return cards_date(value->valuestring,0);
    if(!strcmp(type,"datetime"))return cards_date(value->valuestring,1);
    return 1;
}
static int cards_fields_valid(const cJSON *fields,int limit,const cJSON *snapshot)
{
    if(!cJSON_IsArray(fields)||cJSON_GetArraySize(fields)<1||cJSON_GetArraySize(fields)>limit)return 0;
    const cJSON *f;cJSON_ArrayForEach(f,fields){
        const char *type=js(f,"type");int select=!strcmp(type,"select")||!strcmp(type,"multiselect");
        if(!cards_keys(f," id  label  type  required  value  placeholder  help  min  max  step  maxLength  options  optionsFrom  sourceField  visibleWhen ")||!cards_input_id(js(f,"id"))||!cards_string(f,"label",160,1)||!cards_optional_bool(f,"required")||!cards_string(f,"placeholder",160,0)||!cards_string(f,"help",512,0))return 0;
        for(const cJSON *p=f->next;p;p=p->next)if(!strcmp(js(p,"id"),js(f,"id")))return 0;
        if(strcmp(type,"text")&&strcmp(type,"textarea")&&strcmp(type,"number")&&strcmp(type,"switch")&&strcmp(type,"date")&&strcmp(type,"datetime")&&!select)return 0;
        if(field(f,"maxLength")&&(!cards_number(f,"maxLength",1,4096)||floor(field(f,"maxLength")->valuedouble)!=field(f,"maxLength")->valuedouble))return 0;
        for(const char **key=(const char *[]){"min","max","step",NULL};*key;key++)if(field(f,*key)&&(strcmp(type,"number")||!cards_number(f,*key,!strcmp(*key,"step")?1e-12:-1e15,1e15)))return 0;
        if(field(f,"min")&&field(f,"max")&&field(f,"min")->valuedouble>field(f,"max")->valuedouble)return 0;
        const cJSON *cond=field(f,"visibleWhen");if(cond){
            const cJSON *prior=cards_field(fields,js(cond,"field"));int earlier=0;for(const cJSON *p=fields->child;p&&p!=f;p=p->next)if(p==prior)earlier=1;
            const cJSON *equal=field(cond,"equals");if(!cards_keys(cond," field  equals ")||!earlier||(!cJSON_IsString(equal)&&!cJSON_IsBool(equal)&&!(cJSON_IsNumber(equal)&&isfinite(equal->valuedouble))))return 0;
        }
        if(select){
            const char *from=js(f,"optionsFrom");const cJSON *options=field(f,"options");
            if(*from){
                if(options||(strcmp(from,"instances")&&strcmp(from,"points")))return 0;
                if(!strcmp(from,"points")){const cJSON *source=cards_field(fields,js(f,"sourceField"));int earlier=0;for(const cJSON *p=fields->child;p&&p!=f;p=p->next)if(p==source)earlier=1;if(!source||!earlier||strcmp(js(source,"type"),"select")||strcmp(js(source,"optionsFrom"),"instances"))return 0;}
                else if(field(f,"sourceField"))return 0;
            }else{
                if(field(f,"sourceField")||!cJSON_IsArray(options)||cJSON_GetArraySize(options)<1||cJSON_GetArraySize(options)>128)return 0;
                const cJSON *o;cJSON_ArrayForEach(o,options){if(!cards_keys(o," value  label ")||!cards_string(o,"value",128,1)||!cards_string(o,"label",160,1))return 0;for(const cJSON *p=o->next;p;p=p->next)if(!strcmp(js(p,"value"),js(o,"value")))return 0;}
            }
        }else if(field(f,"options")||field(f,"optionsFrom")||field(f,"sourceField"))return 0;
    }
    cJSON *defaults=cJSON_CreateObject();cJSON_ArrayForEach(f,fields)if(field(f,"value"))put(defaults,js(f,"id"),cJSON_Duplicate(field(f,"value"),1));
    int valid=1;cJSON_ArrayForEach(f,fields)if(!cards_field_value(f,field(defaults,js(f,"id")),defaults,snapshot,0)){valid=0;break;}cJSON_Delete(defaults);return valid;
}
static int cards_group(const cJSON *fields,const cJSON *values,const cJSON *snapshot,int complete,cJSON **normalized)
{
    *normalized=NULL;if(!cJSON_IsObject(values))return 0;
    const cJSON *v;cJSON_ArrayForEach(v,values){if(!v->string||!cards_field(fields,v->string))return 0;for(const cJSON *p=v->next;p;p=p->next)if(p->string&&!strcmp(p->string,v->string))return 0;}
    cJSON *out=cJSON_CreateObject();const cJSON *f;
    cJSON_ArrayForEach(f,fields){
        const cJSON *condition=field(f,"visibleWhen"),*value=field(values,js(f,"id"));
        if(condition&&!cJSON_Compare(field(out,js(condition,"field")),field(condition,"equals"),1))continue;
        if(!cards_field_value(f,value,out,snapshot,complete&&cJSON_IsTrue(field(f,"required")))){cJSON_Delete(out);return 0;}
        if(!cards_empty(value))put(out,js(f,"id"),cJSON_Duplicate(value,1));
    }*normalized=out;return 1;
}
static cJSON *cards_input_defaults(const cJSON *spec)
{
    cJSON *values=cJSON_CreateObject();const cJSON *b,*f;
    cJSON_ArrayForEach(b,field(spec,"blocks")){
        if(!strcmp(js(b,"type"),"form")){cJSON *group=cJSON_CreateObject();cJSON_ArrayForEach(f,field(b,"fields"))if(field(f,"value"))put(group,js(f,"id"),cJSON_Duplicate(field(f,"value"),1));put(values,js(b,"id"),group);}
        else if(!strcmp(js(b,"type"),"editor"))put(values,js(b,"id"),cJSON_Duplicate(field(b,"rows"),1));
    }return values;
}
static int cards_input_block(const cJSON *b,const cJSON *snapshot)
{
    if(!strcmp(js(b,"type"),"form"))return cards_keys(b," type  id  title  fields ")&&cards_fields_valid(field(b,"fields"),24,snapshot);
    if(!cards_keys(b," type  id  title  columns  rows  allowAdd  allowRemove ")||!cards_fields_valid(field(b,"columns"),8,snapshot)||!cards_optional_bool(b,"allowAdd")||!cards_optional_bool(b,"allowRemove"))return 0;
    const cJSON *rows=field(b,"rows"),*row;if(!cJSON_IsArray(rows)||cJSON_GetArraySize(rows)>64)return 0;
    cJSON_ArrayForEach(row,rows){
        if(!cards_keys(row," id  values  selected ")||!cards_input_id(js(row,"id"))||!cards_optional_bool(row,"selected"))return 0;
        for(const cJSON *p=row->next;p;p=p->next)if(!strcmp(js(p,"id"),js(row,"id")))return 0;
        cJSON *normal=NULL;int valid=cards_group(field(b,"columns"),field(row,"values"),snapshot,0,&normal);cJSON_Delete(normal);if(!valid)return 0;
    }return 1;
}
static int cards_steps_valid(const cJSON *spec)
{
    const cJSON *steps=field(spec,"steps"),*step;if(!steps)return 1;
    if(!cJSON_IsArray(steps)||cJSON_GetArraySize(steps)<2||cJSON_GetArraySize(steps)>6)return 0;
    cJSON *used=cJSON_CreateObject();int valid=1;
    cJSON_ArrayForEach(step,steps){
        const cJSON *ids=field(step,"blocks"),*id;
        if(!cards_keys(step," id  title  blocks ")||!cards_input_id(js(step,"id"))||!cards_string(step,"title",160,1)||!cJSON_IsArray(ids)||!ids->child){valid=0;break;}
        for(const cJSON *p=step->next;p;p=p->next)if(!strcmp(js(p,"id"),js(step,"id")))valid=0;
        cJSON_ArrayForEach(id,ids){const cJSON *b=cards_field(field(spec,"blocks"),cJSON_GetStringValue(id)?id->valuestring:"");if(!cJSON_IsString(id)||!b||field(used,id->valuestring)){valid=0;break;}flag(used,id->valuestring,1);}
    }
    const cJSON *b;cJSON_ArrayForEach(b,field(spec,"blocks"))if(!field(used,js(b,"id")))valid=0;cJSON_Delete(used);return valid;
}
static int cards_step_has(const cJSON *card,const char *block,int step)
{
    const cJSON *steps=field(field(card,"spec"),"steps");if(!steps||step<0)return 1;
    const cJSON *id;cJSON_ArrayForEach(id,field(cJSON_GetArrayItem(steps,step),"blocks"))if(!strcmp(id->valuestring,block))return 1;return 0;
}
static cJSON *cards_inputs(cJSON *card,const cJSON *raw,int complete,int step,const cJSON *snapshot)
{
    if(!cJSON_IsObject(raw)||!bounded_json(raw,CARD_INPUT_BYTES))return NULL;
    const cJSON *spec=field(card,"spec"),*b,*part;const cJSON *v;
    cJSON_ArrayForEach(v,raw){b=cards_field(field(spec,"blocks"),v->string?v->string:"");if(!b||(strcmp(js(b,"type"),"form")&&strcmp(js(b,"type"),"editor")))return NULL;for(const cJSON *p=v->next;p;p=p->next)if(p->string&&!strcmp(p->string,v->string))return NULL;}
    cJSON *out=cJSON_CreateObject(),*defaults=field(card,"inputs")?cJSON_Duplicate(field(card,"inputs"),1):cards_input_defaults(spec);
    cJSON_ArrayForEach(b,field(spec,"blocks")){
        const char *type=js(b,"type");if(strcmp(type,"form")&&strcmp(type,"editor"))continue;
        part=field(raw,js(b,"id"));if(!part)part=field(defaults,js(b,"id"));int check=complete&&cards_step_has(card,js(b,"id"),step);
        if(!strcmp(type,"form")){cJSON *group=NULL;if(!cards_group(field(b,"fields"),part,snapshot,check,&group))goto invalid;put(out,js(b,"id"),group);}
        else{
            if(!cJSON_IsArray(part)||cJSON_GetArraySize(part)>64||(check&&!part->child))goto invalid;
            cJSON *rows=cJSON_CreateArray();put(out,js(b,"id"),rows);const cJSON *row;
            cJSON_ArrayForEach(row,part){
                if(!cards_keys(row," id  values  selected ")||!cards_input_id(js(row,"id"))||!cards_optional_bool(row,"selected"))goto invalid;
                for(const cJSON *p=row->next;p;p=p->next)if(!strcmp(js(p,"id"),js(row,"id")))goto invalid;
                const cJSON *original=cards_field(field(b,"rows"),js(row,"id"));if(!original&&!cJSON_IsTrue(field(b,"allowAdd")))goto invalid;
                cJSON *group=NULL;int selected=!cJSON_IsFalse(field(row,"selected"));if(!cards_group(field(b,"columns"),field(row,"values"),snapshot,check&&selected,&group))goto invalid;
                cJSON *copy=cJSON_CreateObject();text(copy,"id",js(row,"id"));put(copy,"values",group);flag(copy,"selected",selected);cJSON_AddItemToArray(rows,copy);
            }
            if(!cJSON_IsTrue(field(b,"allowRemove"))){const cJSON *original;cJSON_ArrayForEach(original,field(b,"rows"))if(!cards_field(rows,js(original,"id")))goto invalid;}
            if(check){int selected=0;cJSON_ArrayForEach(row,rows)selected|=cJSON_IsTrue(field(row,"selected"));if(!selected)goto invalid;}
        }
    }
    cJSON_Delete(defaults);if(!bounded_json(out,CARD_INPUT_BYTES)){cJSON_Delete(out);return NULL;}return out;
invalid:cJSON_Delete(defaults);cJSON_Delete(out);return NULL;
}
