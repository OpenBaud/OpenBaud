#include "proto_x509.h"
#include <stdio.h>
#include <string.h>

typedef struct { const uint8_t *data; size_t size; } reader;
typedef struct { uint8_t tag; pc_span full,value; } element;
static int fail(char *error, size_t size, const char *message)
{
    if (error && size) (void)snprintf(error,size,"%s",message);
    return 0;
}
static int take(reader *r, element *e)
{
    if (r->size<2 || (r->data[0]&0x1f)==0x1f) return 0;
    size_t header=2,length=r->data[1];
    if (length&0x80) {
        size_t n=length&0x7f; length=0;
        if (!n || n>4 || r->size<2+n || !r->data[2]) return 0;
        for (size_t i=0; i<n; i++) length=(length<<8)|r->data[2+i];
        if (length<128) return 0;
        header+=n;
    }
    if (length>r->size-header) return 0;
    e->tag=r->data[0]; e->full=(pc_span){r->data,header+length};
    e->value=(pc_span){r->data+header,length}; r->data+=header+length; r->size-=header+length;
    return 1;
}
static int tagged(reader *r, element *e, uint8_t tag) { return take(r,e)&&e->tag==tag; }
static reader inside(element e) { return (reader){e.value.data,e.value.size}; }
static int same(pc_span a, pc_span b) { return a.size==b.size&&pc_equal(a.data,b.data,a.size); }
static int oid(pc_span actual, const uint8_t *expected, size_t size)
{
    return actual.size==size&&pc_equal(actual.data,expected,size);
}
static int integer(element e, pc_span *positive)
{
    if (e.tag!=2 || !e.value.size || (e.value.data[0]&0x80)) return 0;
    pc_span p=e.value;
    if (p.size>1 && !p.data[0]) {
        if (!(p.data[1]&0x80)) return 0;
        p.data++; p.size--;
    }
    *positive=p; return 1;
}
static int small_integer(element e, unsigned *value)
{
    pc_span p; if (!integer(e,&p)||p.size>4) return 0;
    uint32_t n=0; for (size_t i=0; i<p.size; i++) n=(n<<8)|p.data[i]; *value=n; return 1;
}
static int boolean(element e, unsigned *value)
{
    if (e.tag!=1 || e.value.size!=1 || (e.value.data[0]!=0 && e.value.data[0]!=0xff)) return 0;
    *value=e.value.data[0]!=0; return 1;
}
static int bits(element e, pc_span *content)
{
    if (e.tag!=3 || !e.value.size || e.value.data[0]>7) return 0;
    unsigned padding=e.value.data[0];
    if ((e.value.size==1 && padding) ||
        (e.value.size>1 && (e.value.data[e.value.size-1]&((1u<<padding)-1)))) return 0;
    *content=(pc_span){e.value.data+1,e.value.size-1}; return 1;
}
static const uint8_t rsa_oid[9]={0x2a,0x86,0x48,0x86,0xf7,0x0d,1,1,1};
static const uint8_t sha256_rsa_oid[9]={0x2a,0x86,0x48,0x86,0xf7,0x0d,1,1,0x0b};
static int algorithm(element e, const uint8_t expected[9])
{
    reader r=inside(e); element name,params;
    if (e.tag!=0x30 || !tagged(&r,&name,6)||!oid(name.value,expected,9)) return 0;
    if (r.size && (!tagged(&r,&params,5)||params.value.size)) return 0;
    return !r.size;
}
static int public_key(element e, pc_rsa *key)
{
    reader r=inside(e),k; element alg,bit,seq,n,exponent; pc_span content,modulus;
    if (e.tag!=0x30 || !take(&r,&alg)||!algorithm(alg,rsa_oid)||
        !tagged(&r,&bit,3)||!bits(bit,&content)||bit.value.data[0]||r.size) return 0;
    k=(reader){content.data,content.size}; if (!tagged(&k,&seq,0x30)||k.size) return 0;
    k=inside(seq);
    if (!tagged(&k,&n,2)||!integer(n,&modulus)||modulus.size<256||modulus.size>PC_RSA_BYTES||
        modulus.size%4 || !(modulus.data[0]&0x80) || !(modulus.data[modulus.size-1]&1)||
        !tagged(&k,&exponent,2)||!small_integer(exponent,&key->exponent)||k.size||
        key->exponent<3 || !(key->exponent&1)) return 0;
    memcpy(key->modulus,modulus.data,modulus.size); key->size=modulus.size; return 1;
}
static int decimal(const uint8_t *p, size_t n, unsigned *out)
{
    unsigned value=0;
    for (size_t i=0; i<n; i++) { if (p[i]<'0'||p[i]>'9') return 0; value=value*10+p[i]-'0'; }
    *out=value; return 1;
}
static int leap(unsigned year) { return !(year%4)&&(year%100 || !(year%400)); }
static int date(element e, int64_t *result)
{
    const uint8_t *s=e.value.data; unsigned year,month,day,hour,minute,second;
    size_t offset;
    if (e.tag==0x17 && e.value.size==13) {
        if (!decimal(s,2,&year)) return 0;
        year+=year>=50?1900:2000; offset=2;
    } else if (e.tag==0x18 && e.value.size==15) {
        if (!decimal(s,4,&year)||!year) return 0;
        offset=4;
    } else return 0;
    if (s[e.value.size-1]!='Z'||!decimal(s+offset,2,&month)||!decimal(s+offset+2,2,&day)||
        !decimal(s+offset+4,2,&hour)||!decimal(s+offset+6,2,&minute)||!decimal(s+offset+8,2,&second)||
        month<1||month>12||hour>23||minute>59||second>59) return 0;
    static const unsigned lengths[12]={31,28,31,30,31,30,31,31,30,31,30,31};
    unsigned limit=lengths[month-1]+(month==2?(unsigned)leap(year):0);
    if (!day || day>limit) return 0;
    int64_t days=0;
    if (year>=1970) for (unsigned y=1970; y<year; y++) days+=365+leap(y);
    else for (unsigned y=year; y<1970; y++) days-=365+leap(y);
    for (unsigned m=1; m<month; m++) days+=lengths[m-1]+(m==2?(unsigned)leap(year):0);
    *result=(days+day-1)*86400+(int64_t)hour*3600+minute*60+second; return 1;
}
static int basic(pc_span value, pc_certificate *cert)
{
    reader r={value.data,value.size}; element seq,e;
    if (!tagged(&r,&seq,0x30)||r.size) return 0;
    r=inside(seq);
    if (r.size && r.data[0]==1) { if (!take(&r,&e)||!boolean(e,&cert->ca)) return 0; }
    if (r.size) {
        if (!tagged(&r,&e,2)||!small_integer(e,&cert->path_limit)||!cert->ca) return 0;
        cert->has_path_limit=1;
    }
    return !r.size;
}
static int usage(pc_span value, pc_certificate *cert)
{
    reader r={value.data,value.size}; element e; pc_span content;
    if (!tagged(&r,&e,3)||!bits(e,&content)||r.size||!content.size||content.size>2) return 0;
    cert->has_key_usage=1; cert->key_usage=content.data[0]; return 1;
}
static int extended_usage(pc_span value, pc_certificate *cert)
{
    static const uint8_t server[8]={0x2b,6,1,5,5,7,3,1},client[8]={0x2b,6,1,5,5,7,3,2};
    static const uint8_t any[4]={0x55,0x1d,0x25,0};
    reader r={value.data,value.size}; element seq,e;
    if (!tagged(&r,&seq,0x30)||r.size||!seq.value.size) return 0;
    r=inside(seq);
    cert->has_eku=1;
    while (r.size) {
        if (!tagged(&r,&e,6)||!e.value.size) return 0;
        if (oid(e.value,server,sizeof(server))) cert->eku|=PC_EKU_SERVER;
        if (oid(e.value,client,sizeof(client))) cert->eku|=PC_EKU_CLIENT;
        if (oid(e.value,any,sizeof(any))) cert->eku|=PC_EKU_SERVER|PC_EKU_CLIENT;
    }
    return 1;
}
static int names(pc_span value, pc_certificate *cert)
{
    reader r={value.data,value.size}; element seq,e;
    if (!tagged(&r,&seq,0x30)||r.size||!seq.value.size) return 0;
    r=inside(seq);
    while (r.size) {
        if (!take(&r,&e)) return 0;
        if (e.tag==0x82 || e.tag==0x86) {
            if (!e.value.size||e.value.size>1024) return 0;
            for (size_t i=0; i<e.value.size; i++) if (e.value.data[i]<0x21 || e.value.data[i]>0x7e) return 0;
            if (e.tag==0x82) {
                if (e.value.size>253||cert->dns_count==16) return 0;
                cert->dns[cert->dns_count++]=e.value;
            } else { if (cert->uri_count==8) return 0; cert->uris[cert->uri_count++]=e.value; }
        } else if (e.tag==0x87) {
            if ((e.value.size!=4&&e.value.size!=16)||cert->ip_count==8) return 0;
            cert->ips[cert->ip_count++]=e.value;
        }
    }
    return 1;
}
static int extensions(element container, pc_certificate *cert)
{
    reader r=inside(container); element seq,e,name,critical,content; pc_span seen[32]; size_t count=0;
    if (!tagged(&r,&seq,0x30)||r.size) return 0;
    r=inside(seq);
    while (r.size) {
        if (count==32||!tagged(&r,&e,0x30)) return 0;
        reader extension=inside(e); unsigned required=0;
        if (!tagged(&extension,&name,6)||!name.value.size) return 0;
        for (size_t i=0; i<count; i++) if (same(seen[i],name.value)) return 0;
        seen[count++]=name.value;
        if (extension.size && extension.data[0]==1)
            if (!take(&extension,&critical)||!boolean(critical,&required)) return 0;
        if (!tagged(&extension,&content,4)||extension.size) return 0;
        if (name.value.size==3 && name.value.data[0]==0x55 && name.value.data[1]==0x1d) {
            switch (name.value.data[2]) {
            case 0x13: if (!basic(content.value,cert)) return 0; continue;
            case 0x0f: if (!usage(content.value,cert)) return 0; continue;
            case 0x25: if (!extended_usage(content.value,cert)) return 0; continue;
            case 0x11: if (!names(content.value,cert)) return 0; continue;
            case 0x1e: case 0x24: case 0x36: return 0; /* Unimplemented path constraints. */
            default: break;
            }
        }
        /* Unsupported noncritical extensions do not change the trust decision.
         * Constraints we do not implement, when critical, fail closed. */
        if (required) return 0;
    }
    return 1;
}
int pc_certificate_parse(pc_span der, pc_certificate *cert, char *error, size_t size)
{
    reader r={der.data,der.size},t; element outer,tbs,signature,alg,e,tbs_alg,validity,before,after;
    pc_span serial,sig; unsigned version=0;
    if (!cert || !der.data || !der.size || der.size>PC_CERT_MAX) return fail(error,size,"certificate size invalid");
    memset(cert,0,sizeof(*cert)); cert->der=der;
    if (!tagged(&r,&outer,0x30)||r.size) return fail(error,size,"certificate DER invalid");
    r=inside(outer);
    if (!tagged(&r,&tbs,0x30)||!take(&r,&alg)||!algorithm(alg,sha256_rsa_oid)||
        !tagged(&r,&signature,3)||!bits(signature,&sig)||signature.value.data[0]||r.size)
        return fail(error,size,"certificate signature algorithm or structure unsupported");
    cert->tbs=tbs.full; cert->signature=sig; t=inside(tbs);
    if (t.size && t.data[0]==0xa0) {
        if (!take(&t,&e)) return fail(error,size,"certificate version invalid");
        reader v=inside(e); element number;
        if (!tagged(&v,&number,2)||!small_integer(number,&version)||version>2||v.size)
            return fail(error,size,"certificate version invalid");
    }
    if (!tagged(&t,&e,2)||!integer(e,&serial)||serial.size>20||
        !take(&t,&tbs_alg)||!same(tbs_alg.full,alg.full)||!tagged(&t,&e,0x30))
        return fail(error,size,"certificate issuer or signature fields invalid");
    cert->issuer=e.full;
    if (!tagged(&t,&validity,0x30)) return fail(error,size,"certificate validity missing");
    reader time=inside(validity);
    if (!take(&time,&before)||!take(&time,&after)||time.size||
        !date(before,&cert->not_before)||!date(after,&cert->not_after)||cert->not_after<cert->not_before)
        return fail(error,size,"certificate validity invalid");
    if (!tagged(&t,&e,0x30)) return fail(error,size,"certificate subject invalid");
    cert->subject=e.full;
    if (!take(&t,&e)||!public_key(e,&cert->key)) return fail(error,size,"certificate requires RSA 2048-4096");
    unsigned optional_seen=0;
    while (t.size) {
        if (!take(&t,&e)) return fail(error,size,"certificate trailing fields invalid");
        unsigned flag=e.tag==0x81?1:e.tag==0x82?2:e.tag==0xa3?4:0;
        if (!flag || (optional_seen&flag) || (optional_seen>flag) || (flag==4 && version!=2))
            return fail(error,size,"certificate optional fields invalid");
        optional_seen|=flag;
        if (flag==4 && !extensions(e,cert)) return fail(error,size,"certificate extensions unsupported or invalid");
        if (flag!=4 && (!version||!e.value.size||e.value.data[0]>7))
            return fail(error,size,"certificate unique identifier invalid");
    }
    (void)pc_sha256_hash(der.data,der.size,cert->fingerprint);
    if (error && size) error[0]=0;
    return 1;
}
static uint8_t lower(uint8_t x) { return x>='A'&&x<='Z'?(uint8_t)(x+'a'-'A'):x; }
static int dns_equal(pc_span name, const char *host)
{
    size_t n=strlen(host),offset=0;
    if (n!=name.size) return 0;
    for (size_t i=0; i<n; i++) offset|=lower(name.data[i])^lower((uint8_t)host[i]);
    return !offset;
}
static int dns_match(pc_span name, const char *host)
{
    if (name.size>2 && name.data[0]=='*' && name.data[1]=='.') {
        const char *dot=strchr(host,'.');
        if (!dot || dot==host || strchr(host,'*')) return 0;
        return dns_equal((pc_span){name.data+2,name.size-2},dot+1);
    }
    return dns_equal(name,host);
}
static int identity_matches(const pc_certificate *cert, const pc_identity *id)
{
    if (!id) return 0;
    if (cert->has_eku && !(cert->eku&id->eku)) return 0;
    if (cert->has_key_usage && !(cert->key_usage&0x80)) return 0;
    int matched=0;
    if (id->ip && (id->ip_size==4||id->ip_size==16)) {
        for (unsigned i=0; i<cert->ip_count; i++)
            if (cert->ips[i].size==id->ip_size&&pc_equal(cert->ips[i].data,id->ip,id->ip_size)) matched=1;
    } else if (id->dns && *id->dns) {
        for (unsigned i=0; i<cert->dns_count; i++) if (dns_match(cert->dns[i],id->dns)) matched=1;
    }
    if (id->application_uri && *id->application_uri) {
        int uri=0; size_t n=strlen(id->application_uri);
        for (unsigned i=0; i<cert->uri_count; i++)
            if (cert->uris[i].size==n&&pc_equal(cert->uris[i].data,id->application_uri,n)) uri=1;
        if (!uri) return 0;
        if (!id->dns && !id->ip) matched=1;
    }
    return matched;
}
static int valid_at(const pc_certificate *cert, int64_t now)
{
    return now>=cert->not_before&&now<=cert->not_after;
}
static int issuer_valid(const pc_certificate *issuer, unsigned depth, const pc_identity *id, int64_t now)
{
    return valid_at(issuer,now)&&issuer->ca&&(!issuer->has_key_usage||(issuer->key_usage&4))&&
           (!issuer->has_eku||(issuer->eku&id->eku))&&
           (!issuer->has_path_limit||issuer->path_limit>=depth);
}
static int signed_by(const pc_certificate *cert, const pc_certificate *issuer)
{
    uint8_t hash[32]; (void)pc_sha256_hash(cert->tbs.data,cert->tbs.size,hash);
    int ok=same(cert->issuer,issuer->subject)&&pc_rsa_sha256_verify(&issuer->key,hash,cert->signature);
    pc_wipe(hash,sizeof(hash)); return ok;
}
int pc_certificate_chain(const pc_span *chain, size_t count, const pc_span *trust,
                          size_t trust_count, const pc_identity *id, int64_t now,
                          pc_rsa *peer_key, char *error, size_t size)
{
    pc_certificate peers[PC_CHAIN_MAX],anchors[PC_TRUST_MAX];
    if (!chain||!trust||!id||!count||count>PC_CHAIN_MAX||!trust_count||trust_count>PC_TRUST_MAX)
        return fail(error,size,"certificate chain limit invalid");
    for (size_t i=0; i<count; i++) {
        if (!pc_certificate_parse(chain[i],peers+i,error,size)||!valid_at(peers+i,now))
            return fail(error,size,"peer certificate invalid or outside validity period");
        for (size_t j=0; j<i; j++) if (pc_equal(peers[i].fingerprint,peers[j].fingerprint,32))
            return fail(error,size,"certificate chain cycle");
    }
    if (peers[0].ca||!identity_matches(peers,id)) return fail(error,size,"peer certificate identity or purpose mismatch");
    for (size_t i=0; i<trust_count; i++)
        if (!pc_certificate_parse(trust[i],anchors+i,error,size)) return 0;
    for (size_t i=0; i<count; i++) {
        for (size_t j=0; j<trust_count; j++) {
            if (pc_equal(peers[i].fingerprint,anchors[j].fingerprint,32)) {
                if (!valid_at(anchors+j,now)) return fail(error,size,"trust certificate expired");
                if (peer_key) *peer_key=peers[0].key;
                if (error && size) error[0]=0;
                return 1;
            }
        }
        if (i+1<count) {
            if (!issuer_valid(peers+i+1,(unsigned)i,id,now)||!signed_by(peers+i,peers+i+1))
                return fail(error,size,"certificate chain issuer or signature invalid");
        } else {
            for (size_t j=0; j<trust_count; j++) {
                if (issuer_valid(anchors+j,(unsigned)i,id,now)&&signed_by(peers+i,anchors+j)) {
                    if (peer_key) *peer_key=peers[0].key;
                    if (error && size) error[0]=0;
                    return 1;
                }
            }
        }
    }
    return fail(error,size,"certificate chain is not trusted");
}
static int base64(uint8_t c)
{
    if (c>='A'&&c<='Z') return c-'A';
    if (c>='a'&&c<='z') return c-'a'+26;
    if (c>='0'&&c<='9') return c-'0'+52;
    if (c=='+') return 62;
    if (c=='/') return 63;
    return -1;
}
static const uint8_t *find_text(pc_span input, const char *text)
{
    size_t n=strlen(text); if (n>input.size) return NULL;
    for (size_t i=0; i<=input.size-n; i++) if (!memcmp(input.data+i,text,n)) return input.data+i;
    return NULL;
}
int pc_certificate_pem(pc_span input, uint8_t *der, size_t capacity, size_t *der_size, size_t *consumed)
{
    static const char begin[]="-----BEGIN CERTIFICATE-----",end[]="-----END CERTIFICATE-----";
    if (!input.data||!der||!der_size||!consumed) return 0;
    const uint8_t *start=find_text(input,begin); if (!start) return 0;
    start+=sizeof(begin)-1; pc_span remaining={start,input.size-(size_t)(start-input.data)};
    const uint8_t *finish=find_text(remaining,end); if (!finish) return 0;
    uint8_t quartet[4]; size_t used=0,out=0; int ended=0;
    for (const uint8_t *p=start; p<finish; p++) {
        if (*p==' '||*p=='\r'||*p=='\n'||*p=='\t') continue;
        if (ended) return 0;
        int value=*p=='='?64:base64(*p); if (value<0) return 0;
        quartet[used++]=(uint8_t)value;
        if (used==4) {
            if (quartet[0]>=64||quartet[1]>=64||(quartet[2]==64&&quartet[3]!=64)) return 0;
            size_t n=quartet[2]==64?1:quartet[3]==64?2:3;
            if (n>capacity-out||(n==1&&(quartet[1]&15))||(n==2&&(quartet[2]&3))) return 0;
            der[out++]=(uint8_t)((quartet[0]<<2)|(quartet[1]>>4));
            if (n>1) der[out++]=(uint8_t)((quartet[1]<<4)|(quartet[2]>>2));
            if (n>2) der[out++]=(uint8_t)((quartet[2]<<6)|quartet[3]);
            ended=n<3; used=0;
        }
    }
    if (used || !out) return 0;
    *der_size=out; *consumed=(size_t)(finish-input.data)+sizeof(end)-1; return 1;
}
