#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netdb.h>
#include <netinet/in.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/select.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static const char *TV_HOST = NULL;   /* di-resolve: env TV_HOST > config.env > ARP > REST lintas subnet */
static const char *CFG_PATH = "/root/tv/config.env";
static const char *PAIR_COOLDOWN_PATH = "/root/tv/data/last_pair_attempt";
static const char *TV_MAC = "04:cb:01:e7:7e:5a";
static char *read_token(void);
static int cmd_power(int want_on);
static void sleep_ms(int ms);
static const char *CACHE_PATH = "/root/tv/data/cdp_port";
static const char *TOKEN_PATH = "/root/opencode/samsung_tv_token.json";
static const char *APP_ID = "xvvl3S1bvH.TizenBrewStandalone";
/* Nama modul player di window._yttv berubah-ubah tiap update bundle YouTube TV
   (Gn -> Mn, dst.); Gn kini dipakai service internal {serviceId}. Cari objek
   player yang benar secara dinamis, tetap kompatibel dengan Gn lama. */
#define PLAYER_JS "(function(){var y=window._yttv;if(!y)return null;" \
  "if(y.Gn&&typeof y.Gn.loadVideoById==='function')return y.Gn;" \
  "for(var k in y){var x=y[k];if(x&&typeof x.loadVideoById==='function'&&" \
  "typeof x.getVideoData==='function')return x;}return null;})()"
static const char *LAST_VID_PATH = "/root/tv/data/last_vid";
static const char *LOOP_PATH = "/root/tv/data/loop";
static const char *LAST_POS_PATH = "/root/tv/data/last_pos";
static const char *WATCH_PID_PATH = "/root/tv/data/watch.pid";
static const char *INSTANCE_LOCK_PATH = "/root/tv/data/tvplay.lock";
static int SCAN_LO = 30000;
static int SCAN_HI = 50000;
static int SCAN_BATCH = 2048;
static int TV_DMR_PORT = 9197;
static int OPT_LOOP = -1;   /* -1=ikuti state file, 1=on, 0=off */

static void die(const char *msg){ fprintf(stderr,"error: %s\n",msg); exit(1); }
static void die2(const char *a,const char *b){ fprintf(stderr,"error: %s: %s\n",a,b); exit(1); }

static double now_ms(void){ struct timespec ts; clock_gettime(CLOCK_MONOTONIC,&ts); return (double)ts.tv_sec*1000.0 + (double)ts.tv_nsec/1e6; }
static double t_mark=0;
static int g_quiet=0;
#define TLOGF(...) do{ if(!g_quiet) fprintf(stderr, __VA_ARGS__); }while(0)
#define TMARK(msg) do{ if(getenv("TVPLAY_DEBUG")&&!g_quiet){ double _n=now_ms(); TLOGF("[tvplay] %-18s %7.1f ms\n", msg, t_mark>0?_n-t_mark:0.0); t_mark=_n; } }while(0)

static int connect_tcp(const char *host, int port, int timeout_ms){
    struct sockaddr_in sa; memset(&sa,0,sizeof(sa));
    sa.sin_family = AF_INET; sa.sin_port = htons(port);
    if(inet_pton(AF_INET, host, &sa.sin_addr)!=1) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if(fd<0) return -1;
    int flags = fcntl(fd,F_GETFL,0); fcntl(fd,F_SETFL,flags|O_NONBLOCK);
    int r = connect(fd,(struct sockaddr*)&sa,sizeof(sa));
    if(r<0 && errno!=EINPROGRESS){ close(fd); return -1; }
    /* poll(): aman untuk fd besar (select/fd_set overflow saat scan ribuan port) */
    struct pollfd pfd; pfd.fd=fd; pfd.events=POLLOUT; pfd.revents=0;
    r = poll(&pfd,1,timeout_ms);
    if(r<=0){ close(fd); return -1; }
    int err=0; socklen_t el=sizeof(err); getsockopt(fd,SOL_SOCKET,SO_ERROR,&err,&el);
    if(err){ close(fd); return -1; }
    fcntl(fd,F_SETFL,flags);
    struct timeval rtv; rtv.tv_sec=5; rtv.tv_usec=0;
    setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&rtv,sizeof(rtv));
    setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&rtv,sizeof(rtv));
    return fd;
}

static int send_all(int fd,const void *buf,size_t len){
    const char *p=buf; while(len>0){ ssize_t n=send(fd,p,len,0); if(n<=0) return -1; p+=n; len-=n; } return 0;
}

/* baca HTTP response; berhenti begitu Content-Length terpenuhi (tidak menunggu close/timeout) */
static char *recv_http_all(int fd, size_t cap0, size_t *outlen){
    size_t cap=cap0, len=0;
    char *buf=malloc(cap); if(!buf) return NULL;
    long cl=-1; size_t body_start=0; int have_hdr=0;
    for(;;){
        if(len+4096>cap){ cap*=2; char *nb=realloc(buf,cap); if(!nb){free(buf);return NULL;} buf=nb; }
        ssize_t n=recv(fd,buf+len,cap-len-1,0);
        if(n<=0) break;
        len+=n; buf[len]=0;
        if(!have_hdr){
            char *h=strstr(buf,"\r\n\r\n");
            if(h && (size_t)(h-buf+4)<=len){
                have_hdr=1;
                body_start=(size_t)(h-buf)+4;
                const char *clp=NULL;
                for(const char *q=buf; q<h; q++){
                    if(!strncasecmp(q,"content-length:",15)){ clp=q+15; break; }
                }
                if(clp) cl=strtol(clp,NULL,10);
                /* setelah header, jangan tunggu close: timeout dipendekkan */
                struct timeval st; st.tv_sec=0; st.tv_usec=250000;
                setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&st,sizeof(st));
            }
        }
        /* body sudah lengkap (Content-Length terpenuhi) -> langsung selesai */
        if(have_hdr && cl>=0 && (long)(len-body_start)>=cl) break;
    }
    if(outlen) *outlen=len;
    return buf;
}

static char *http_get(const char *host,int port,const char *path){
    int fd=connect_tcp(host,port,1500); if(fd<0) return NULL;
    char req[512]; snprintf(req,sizeof(req),"GET %s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\n\r\n",path,host,port);
    if(send_all(fd,req,strlen(req))<0){ close(fd); return NULL; }
    char *buf=recv_http_all(fd,65536,NULL);
    close(fd);
    if(!buf) return NULL;
    char *body=strstr(buf,"\r\n\r\n"); if(!body){ free(buf); return NULL; }
    body+=4;
    char *out=strdup(body); free(buf); return out;
}

static char *http_get_auth(const char *host,int port,const char *path,const char *auth_header){
    int fd=connect_tcp(host,port,1500); if(fd<0) return NULL;
    char req[1600];
    if(auth_header && *auth_header)
        snprintf(req,sizeof(req),"GET %s HTTP/1.1\r\nHost: %s:%d\r\nAuthorization: %s\r\nConnection: close\r\n\r\n",path,host,port,auth_header);
    else
        snprintf(req,sizeof(req),"GET %s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\n\r\n",path,host,port);
    if(send_all(fd,req,strlen(req))<0){ close(fd); return NULL; }
    char *buf=recv_http_all(fd,16384,NULL);
    close(fd);
    if(!buf) return NULL;
    char *body=strstr(buf,"\r\n\r\n"); if(!body){ free(buf); return NULL; }
    body+=4;
    char *out=strdup(body); free(buf); return out;
}

static int http_post(const char *host,int port,const char *path,const char *auth_header){
    int fd=connect_tcp(host,port,4000); if(fd<0) return -1;
    char req[1024];
    if(auth_header && *auth_header){
        snprintf(req,sizeof(req),"POST %s HTTP/1.1\r\nHost: %s:%d\r\nAuthorization: %s\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",path,host,port,auth_header);
    } else {
        snprintf(req,sizeof(req),"POST %s HTTP/1.1\r\nHost: %s:%d\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",path,host,port);
    }
    if(send_all(fd,req,strlen(req))<0){ close(fd); return -1; }
    char buf[2048]={0}; size_t len=0;
    while(len+1<sizeof(buf)){
        ssize_t n=recv(fd,buf+len,sizeof(buf)-1-len,0); if(n<=0) break; len+=n; buf[len]=0; if(strstr(buf,"\r\n\r\n")) { /* drain a bit */ break; }
    }
    close(fd);
    /* consider 2xx success */
    return (strstr(buf," 200 ")||strstr(buf," 201 ")||strstr(buf," 204 ")) ? 0 : -2;
}

static int http_delete(const char *host,int port,const char *path,const char *auth_header){
    int fd=connect_tcp(host,port,2000); if(fd<0) return -1;
    char req[1600];
    snprintf(req,sizeof(req),"DELETE %s HTTP/1.1\r\nHost: %s:%d\r\nAuthorization: %s\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",path,host,port,auth_header);
    if(send_all(fd,req,strlen(req))<0){ close(fd); return -1; }
    char *buf=recv_http_all(fd,4096,NULL);
    close(fd);
    if(!buf) return -1;
    int ok=(strstr(buf," 200 ")!=NULL);
    free(buf);
    return ok?0:-2;
}

static char *http_post_soap(const char *host,int port,const char *path,const char *action,const char *body_xml){
    int fd=connect_tcp(host,port,4000); if(fd<0) return NULL;
    char hdr[1024];
    int blen=(int)strlen(body_xml);
    snprintf(hdr,sizeof(hdr),
        "POST %s HTTP/1.1\r\nHost: %s:%d\r\nContent-Type: text/xml; charset=\"utf-8\"\r\n"
        "SOAPACTION: \"urn:schemas-upnp-org:service:RenderingControl:1#%s\"\r\n"
        "Content-Length: %d\r\nConnection: close\r\n\r\n", path, host, port, action, blen);
    if(send_all(fd,hdr,strlen(hdr))<0){ close(fd); return NULL; }
    if(send_all(fd,body_xml,blen)<0){ close(fd); return NULL; }
    char *buf=recv_http_all(fd,16384,NULL);
    close(fd);
    if(!buf) return NULL;
    char *body=strstr(buf,"\r\n\r\n");
    char *out=strdup(body?body+4:buf); free(buf); return out;
}

static int xml_get_tag_int(const char *xml, const char *tag, int *out){
    char open[128], close[128];
    snprintf(open,sizeof(open),"<%s>",tag);
    snprintf(close,sizeof(close),"</%s>",tag);
    const char *p=strstr(xml,open); if(!p) return 0;
    p+=strlen(open);
    const char *q=strstr(p,close); if(!q) return 0;
    char tmp[64]; size_t n=q-p; if(n>=sizeof(tmp)) n=sizeof(tmp)-1;
    memcpy(tmp,p,n); tmp[n]=0;
    *out=atoi(tmp); return 1;
}

static char *soap_rendering_action(const char *action, const char *args){
    const char *tpl = "<?xml version=\"1.0\"?>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
        "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
        "<s:Body><u:%s xmlns:u=\"urn:schemas-upnp-org:service:RenderingControl:1\">"
        "<InstanceID>0</InstanceID>%s</u:%s></s:Body></s:Envelope>";
    size_t cap=strlen(tpl)+strlen(action)*2+strlen(args)+64;
    char *body=malloc(cap); if(!body) return NULL;
    snprintf(body,cap,tpl,action,args,action);
    char *resp=http_post_soap(TV_HOST, TV_DMR_PORT, "/upnp/control/RenderingControl1", action, body);
    free(body);
    return resp;
}

static int cmd_vol(int argc, char **argv, int argi){
    /* tvplay vol [get] | tvplay vol <0-100> */
    if(argi>=argc || !strcmp(argv[argi],"get")){
        char *r=soap_rendering_action("GetVolume","<Channel>Master</Channel>");
        if(!r){ fprintf(stderr,"error: gagal GetVolume (UPnP %s:%d)\n", TV_HOST, TV_DMR_PORT); return 1; }
        int v=-1; if(!xml_get_tag_int(r,"CurrentVolume",&v)){
            /* try without namespace issues - tag may be prefixed? usually not in body */
            fprintf(stderr,"error: respons GetVolume tidak dipahami\n%s\n", r); free(r); return 1;
        }
        free(r);
        /* also get mute */
        char *r2=soap_rendering_action("GetMute","<Channel>Master</Channel>");
        int m=-1; if(r2){ xml_get_tag_int(r2,"CurrentMute",&m); free(r2); }
        if(m>=0) printf("volume=%d mute=%d\n", v, m);
        else printf("volume=%d\n", v);
        return 0;
    }
    /* set: absolut 0-100 atau relatif +N / -N (clamp 0..100) */
    const char *val=argv[argi];
    long n=0;
    int relative=(*val=='+' || *val=='-');
    if(relative && !val[1]) n=(*val=='+')?1:-1;
    else {
        char *end=NULL; n=strtol(val,&end,10);
        if(!end || *end!='\0' || (!relative && (n<0 || n>100))){
            fprintf(stderr,"error: volume harus 0-100, +N, -N atau 'get'\n"); return 2;
        }
    }
    if(relative){
        char *r=soap_rendering_action("GetVolume","<Channel>Master</Channel>");
        int cur=-1;
        if(!r || !xml_get_tag_int(r,"CurrentVolume",&cur)){
            fprintf(stderr,"error: gagal baca volume saat ini (UPnP %s:%d)\n", TV_HOST, TV_DMR_PORT);
            free(r); return 1;
        }
        free(r);
        n=cur+n;
        if(n<0) n=0;
        if(n>100) n=100;
    }
    char args[128]; snprintf(args,sizeof(args),"<Channel>Master</Channel><DesiredVolume>%ld</DesiredVolume>", n);
    char *r=soap_rendering_action("SetVolume", args);
    if(!r){ fprintf(stderr,"error: gagal SetVolume (UPnP %s:%d)\n", TV_HOST, TV_DMR_PORT); return 1; }
    free(r);
    /* confirm */
    char *r2=soap_rendering_action("GetVolume","<Channel>Master</Channel>");
    int v=-1; if(r2){ xml_get_tag_int(r2,"CurrentVolume",&v); free(r2); }
    printf("volume=%ld ok (now %d)\n", n, v);
    return 0;
}

static int cmd_mute(int argc, char **argv, int argi){
    if(argi>=argc || !strcmp(argv[argi],"get")){
        char *r=soap_rendering_action("GetMute","<Channel>Master</Channel>");
        if(!r){ fprintf(stderr,"error: gagal GetMute\n"); return 1; }
        int m=-1; xml_get_tag_int(r,"CurrentMute",&m); free(r);
        printf("mute=%d\n", m); return 0;
    }
    const char *val=argv[argi];
    int m = (!strcmp(val,"1")||!strcmp(val,"on")||!strcmp(val,"true")) ? 1 :
            (!strcmp(val,"0")||!strcmp(val,"off")||!strcmp(val,"false")) ? 0 : -1;
    if(m<0){ fprintf(stderr,"error: mute harus 0|1|on|off\n"); return 2; }
    char args[128]; snprintf(args,sizeof(args),"<Channel>Master</Channel><DesiredMute>%d</DesiredMute>", m);
    char *r=soap_rendering_action("SetMute", args);
    if(!r){ fprintf(stderr,"error: gagal SetMute\n"); return 1; }
    free(r);
    char *r2=soap_rendering_action("GetMute","<Channel>Master</Channel>");
    int now=-1; if(r2){ xml_get_tag_int(r2,"CurrentMute",&now); free(r2); }
    printf("mute=%d ok (now %d)\n", m, now);
    return 0;
}

/* ------------------------------------------------- host discovery & power */
/* Baca nilai "key=value" dari /root/tv/config.env (tanpa IP hardcode di source). */
static int cfg_get(const char *key, char *out, size_t outsz){
    FILE *f=fopen(CFG_PATH,"r"); if(!f) return 0;
    char line[512]; int ok=0; size_t kl=strlen(key);
    while(fgets(line,sizeof(line),f)){
        if(strncmp(line,key,kl) || line[kl]!='=') continue;
        char *v=line+kl+1; size_t n=strlen(v);
        while(n && (v[n-1]=='\n'||v[n-1]=='\r'||v[n-1]==' '||v[n-1]=='\t')) v[--n]=0;
        while(*v==' '||*v=='\t') v++;
        if(*v){ snprintf(out,outsz,"%s",v); ok=1; }
        break;
    }
    fclose(f); return ok;
}

/* Tulis key=value ke config.env (pertahankan baris lain). */
static int cfg_set(const char *key, const char *val){
    char tmp[600]; snprintf(tmp,sizeof(tmp),"%s.tmp",CFG_PATH);
    FILE *f=fopen(CFG_PATH,"r"); if(!f) return -1;
    FILE *o=fopen(tmp,"w"); if(!o){ fclose(f); return -1; }
    char line[1024]; int found=0; size_t kl=strlen(key);
    while(fgets(line,sizeof(line),f)){
        if(!strncmp(line,key,kl) && line[kl]=='='){
            fprintf(o,"%s=%s\n",key,val); found=1;
        } else fputs(line,o);
    }
    fclose(f);
    if(!found) fprintf(o,"%s=%s\n",key,val);
    if(fclose(o)!=0 || rename(tmp,CFG_PATH)!=0){ unlink(tmp); return -1; }
    return 0;
}

static void write_token_file(const char *host, const char *tok){
    char tmp[600]; snprintf(tmp,sizeof(tmp),"%s.tmp",TOKEN_PATH);
    FILE *f=fopen(tmp,"w"); if(!f) return;
    fprintf(f,"{\"ip\":\"%s\",\"token\":\"%s\",\"saved\":\"\"}\n",host?host:"",tok);
    fclose(f);
    if(rename(tmp,TOKEN_PATH)!=0) unlink(tmp);
}

static int host_answers(const char *host,int port){
    int fd=connect_tcp(host,port,800);
    if(fd<0) return 0;
    close(fd); return 1;
}

/* Cari IP TV dari tabel ARP berdasarkan MAC (sama seperti scripts/discover.sh). */
static char *discover_host_from_arp(void){
    FILE *f=fopen("/proc/net/arp","r"); if(!f) return NULL;
    char line[512];
    while(fgets(line,sizeof(line),f)){
        char ip[64]={0}, mac[64]={0};
        if(sscanf(line,"%63s %*s %*s %63s",ip,mac)==2 && !strcasecmp(mac,TV_MAC)){
            fclose(f); return strdup(ip);
        }
    }
    fclose(f); return NULL;
}

static int is_samsung_tv(const char *ip){
    char *b=http_get_auth(ip,8001,"/api/v2/",NULL);
    if(!b) return 0;
    int ok=(strstr(b,"UA55U8000FKXXD")!=NULL || strstr(b,"Crystal UHD")!=NULL);
    free(b); return ok;
}

static void add_prefix(int *pfx, int *n, int p){
    if(p<0 || p>255 || *n>=32) return;
    for(int i=0;i<*n;i++) if(pfx[i]==p) return;
    pfx[(*n)++]=p;
}

static void add_ip_unique(char (*ips)[16], int *cnt, int max, const char *ip){
    if(!ip || !*ip || *cnt>=max) return;
    for(int i=0;i<*cnt;i++) if(!strcmp(ips[i],ip)) return;
    snprintf(ips[*cnt],16,"%s",ip);
    (*cnt)++;
}

/* Discovery REST /api/v2/ lintas subnet (tanpa token) + auto-sync config.env.
   Dipakai bila config.env dan ARP tidak menjawab (mis. TV pindah subnet). */
static char *discover_host_rest(const char *old_host){
    int pfx[32], np=0;
    /* subnet lokal & gateway didahulukan */
    struct ifaddrs *ifa=NULL;
    if(getifaddrs(&ifa)==0){
        for(struct ifaddrs *p=ifa;p;p=p->ifa_next){
            if(!p->ifa_addr || p->ifa_addr->sa_family!=AF_INET) continue;
            struct sockaddr_in *s=(struct sockaddr_in*)p->ifa_addr;
            unsigned char *b=(unsigned char*)&s->sin_addr;
            if(b[0]==192 && b[1]==168) add_prefix(pfx,&np,b[2]);
        }
        freeifaddrs(ifa);
    }
    FILE *f=fopen("/proc/net/route","r");
    if(f){
        char line[512];
        while(fgets(line,sizeof(line),f)){
            unsigned dst=0,gw=0;
            if(sscanf(line,"%*s %x %x",&dst,&gw)==2 && dst==0) add_prefix(pfx,&np,gw&0xff);
        }
        fclose(f);
    }
    const char *files[]={CFG_PATH,"/root/tv/README.md"};
    for(int fi=0;fi<2;fi++){
        FILE *ff=fopen(files[fi],"r"); if(!ff) continue;
        char line[1024];
        while(fgets(line,sizeof(line),ff)){
            char *p=line;
            while((p=strstr(p,"192.168."))!=NULL){
                add_prefix(pfx,&np,atoi(p+8));
                p+=8;
            }
        }
        fclose(ff);
    }
    const int common[]={50,52,1,4,110,100,2,10};
    for(size_t i=0;i<sizeof(common)/sizeof(common[0]);i++) add_prefix(pfx,&np,common[i]);

    int max=np*254+8;
    char (*ips)[16]=calloc((size_t)max,16);
    if(!ips) return NULL;
    int cnt=0;
    add_ip_unique(ips,&cnt,max,old_host);
    char *arp=discover_host_from_arp();
    add_ip_unique(ips,&cnt,max,arp); free(arp);
    for(int i=0;i<np;i++){
        for(int h=1;h<=254;h++){
            char ip[32]; snprintf(ip,sizeof(ip),"192.168.%d.%d",pfx[i],h);
            add_ip_unique(ips,&cnt,max,ip);
        }
    }
    char *hit=NULL;
    for(int base=0;base<cnt && !hit;base+=1024){
        int hi2=base+1024; if(hi2>cnt) hi2=cnt;
        struct pollfd pfds[1024]; int idx[1024], nf=0;
        for(int i=base;i<hi2;i++){
            int fd=socket(AF_INET,SOCK_STREAM,0); if(fd<0) continue;
            int fl=fcntl(fd,F_GETFL,0); fcntl(fd,F_SETFL,fl|O_NONBLOCK);
            struct sockaddr_in sa; memset(&sa,0,sizeof(sa));
            sa.sin_family=AF_INET; sa.sin_port=htons(8001);
            inet_pton(AF_INET,ips[i],&sa.sin_addr);
            int r=connect(fd,(struct sockaddr*)&sa,sizeof(sa));
            if(r==0 || errno==EINPROGRESS){ pfds[nf].fd=fd; pfds[nf].events=POLLOUT; pfds[nf].revents=0; idx[nf]=i; nf++; }
            else close(fd);
        }
        if(nf==0) continue;
        poll(pfds,nf,80);
        for(int j=0;j<nf && !hit;j++){
            int err=0; socklen_t el=sizeof(err);
            getsockopt(pfds[j].fd,SOL_SOCKET,SO_ERROR,&err,&el);
            if(err==0 && (pfds[j].revents & (POLLOUT|POLLERR|POLLHUP)) && is_samsung_tv(ips[idx[j]]))
                hit=strdup(ips[idx[j]]);
            close(pfds[j].fd);
        }
    }
    free(ips);
    return hit;
}

static void resolve_host(void){
    const char *envh=getenv("TV_HOST");
    if(envh && *envh){ TV_HOST=envh; return; }
    static char host[64];
    int has_cfg=cfg_get("TV_HOST",host,sizeof(host));
    if(has_cfg && host_answers(host,8001)){ TV_HOST=host; return; }
    char *arp=discover_host_from_arp();
    if(arp){
        if(host_answers(arp,8001)){
            snprintf(host,sizeof(host),"%s",arp); free(arp);
            cfg_set("TV_HOST",host); TV_HOST=host; return;
        }
        free(arp);
    }
    char *found=discover_host_rest(has_cfg?host:NULL);
    if(found){
        snprintf(host,sizeof(host),"%s",found); free(found);
        cfg_set("TV_HOST",host); TV_HOST=host; return;
    }
    /* TV standby bisa saja tidak menjawab: tetap pakai IP terakhir dari config.env */
    if(has_cfg){ TV_HOST=host; return; }
    die("IP TV tidak diketahui: set TV_HOST atau jalankan /root/tv/scripts/discover.sh");
}

static int safe_arg(const char *s){
    if(!s || !*s) return 0;
    for(; *s; s++){
        if(!(isalnum((unsigned char)*s) || *s=='.' || *s=='-' || *s=='_' || *s==':')) return 0;
    }
    return 1;
}

static char *read_ws_token(void){
    char t[128];
    if(cfg_get("TV_TOKEN",t,sizeof(t)) && *t) return strdup(t);
    return read_token(); /* fallback: /root/opencode/samsung_tv_token.json */
}

static int port_alive(int port){
    char *b=http_get(TV_HOST,port,"/json/version");
    if(!b) return 0; int ok=(strstr(b,"webSocketDebuggerUrl")!=NULL); free(b); return ok;
}

/* extract first ws:// URL for a page whose url contains "youtube.com" (prefer) or any page */
static char *find_ws_url(int port){
    char *b=http_get(TV_HOST,port,"/json/list"); if(!b) return NULL;
    /* find page objects; prefer youtube */
    char *best=NULL; char *fallback=NULL;
    char *p=b;
    while((p=strstr(p,"\"webSocketDebuggerUrl\""))!=NULL){
        char *q=strchr(p,':'); if(!q) break; q=strchr(q,'"'); if(!q) break; q++;
        char *end=strchr(q,'"'); if(!end) break;
        size_t l=end-q;
        char *url=malloc(l+1); memcpy(url,q,l); url[l]=0;
        /* find enclosing object context: look backwards/forwards for "type":"page" and "url" */
        /* crude: check window around this match */
        char win_start[8]; (void)win_start;
        /* search forward from end for type/page within next 400 chars */
        char *ctx_start=p; while(ctx_start>b && (p-ctx_start)<800) ctx_start--;
        char *ctx_end=end+800; /* bounded by string end anyway */
        /* determine if this object is a page and if youtube */
        /* look for "type" near */
        char *typep=strstr(end, "\"type\""); int is_page=0; int is_yt=0;
        if(typep && (typep-end) < 300){ is_page = (strstr(typep, "\"page\"")!=NULL && (strstr(typep,"\"page\"")-typep) < 20); }
        /* also look backward for type */
        if(!is_page){
            char *tb=ctx_start; char *last=NULL; while((tb=strstr(tb,"\"type\"")) && tb<p){ last=tb; tb++; }
            if(last && (p-last)<400) is_page = (strstr(last,"\"page\"")!=NULL && (strstr(last,"\"page\"")-last) < 20);
        }
        /* look for youtube in nearby url field */
        char *urlp=strstr(end,"\"url\""); if(urlp && (urlp-end)<400){ is_yt = (strstr(urlp,"youtube.com")!=NULL && ((strstr(urlp,"youtube.com")-urlp) < 300)); }
        if(!is_yt){ char *ub=ctx_start; char *lastu=NULL; while((ub=strstr(ub,"\"url\""))&&ub<p){lastu=ub;ub++;} if(lastu && (p-lastu)<800) is_yt=(strstr(lastu,"youtube.com")!=NULL && ((strstr(lastu,"youtube.com")-lastu)<400)); }
        if(is_page){
            if(is_yt && !best) best=url;
            else if(!fallback) fallback=url;
            else free(url);
        } else {
            free(url);
        }
        p=end;
    }
    free(b);
    if(best){ if(fallback) free(fallback); return best; }
    return fallback;
}

static int read_cache_port(void){
    FILE *f=fopen(CACHE_PATH,"r"); if(!f) return 0; int p=0; fscanf(f,"%d",&p); fclose(f); return p;
}
static int read_small_file(const char *path, char *out, size_t outsz){
    if(!out || outsz==0) return 0;
    out[0]=0;
    FILE *f=fopen(path,"r"); if(!f) return 0;
    size_t n=fread(out,1,outsz-1,f); fclose(f);
    if(n==(size_t)-1) n=0;
    out[n]=0;
    while(n>0 && (out[n-1]=='\n'||out[n-1]=='\r'||out[n-1]==' ')) out[--n]=0;
    return n>0;
}

/* Tulis state lewat file sementara + rename: pembaca tidak pernah melihat file
   setengah terisi (dulu truncate dulu, bisa terbaca kosong saat ada restart). */
static void write_small_file(const char *path, const char *val){
    char tmp[512];
    snprintf(tmp,sizeof(tmp),"%s.tmp",path);
    FILE *f=fopen(tmp,"w"); if(!f) return;
    fputs(val?val:"",f); fputc('\n',f);
    if(fclose(f)!=0){ unlink(tmp); return; }
    if(rename(tmp,path)!=0) unlink(tmp);
}
static void write_cache_port(int port){
    char v[32]; snprintf(v,sizeof(v),"%d",port);
    write_small_file(CACHE_PATH,v);
}
static int saved_loop(void){ char b[32]; if(!read_small_file(LOOP_PATH,b,sizeof(b))) return -1; return (b[0]=='1')?1:0; }
static double saved_pos(void){ char b[32]; if(!read_small_file(LAST_POS_PATH,b,sizeof(b))) return 0; return atof(b); }

static int scan_for_port(void){
    /* scan cepat: connect nonblocking per batch besar, tunggu dengan poll()
       (select/fd_set tidak aman untuk ribuan fd: FD_SETSIZE overflow) */
    int batch=SCAN_BATCH;
    if(batch<64) batch=64;
    if(batch>4096) batch=4096;

    for(int base=SCAN_LO;base<SCAN_HI;base+=batch){
        int hi2=base+batch; if(hi2>SCAN_HI) hi2=SCAN_HI;
        int nf=0;
        static struct pollfd pfds[4096];
        static int ports[4096];
        for(int p=base;p<hi2;p++){
            struct sockaddr_in sa; memset(&sa,0,sizeof(sa));
            sa.sin_family=AF_INET; sa.sin_port=htons(p); inet_pton(AF_INET,TV_HOST,&sa.sin_addr);
            int fd=socket(AF_INET,SOCK_STREAM,0); if(fd<0) continue;
            int flags=fcntl(fd,F_GETFL,0); fcntl(fd,F_SETFL,flags|O_NONBLOCK);
            int r=connect(fd,(struct sockaddr*)&sa,sizeof(sa));
            if(r==0 || errno==EINPROGRESS){
                pfds[nf].fd=fd; pfds[nf].events=POLLOUT; pfds[nf].revents=0;
                ports[nf]=p; nf++;
            } else {
                close(fd);
            }
        }
        if(nf==0) continue;
        int pr=poll(pfds,nf,150); /* 150ms per batch */
        if(pr<=0){ for(int i=0;i<nf;i++) close(pfds[i].fd); continue; }

        int hit=-1;
        for(int i=0;i<nf;i++){
            if(!(pfds[i].revents & (POLLOUT|POLLERR|POLLHUP))) { close(pfds[i].fd); continue; }
            int err=0; socklen_t el=sizeof(err);
            getsockopt(pfds[i].fd,SOL_SOCKET,SO_ERROR,&err,&el);
            close(pfds[i].fd); pfds[i].fd=-1;
            if(err!=0) continue;
            char *lst=http_get(TV_HOST,ports[i],"/json/list");
            if(lst){
                /* validasi /json/version dulu: port CDP palsu (mis. layanan
                   lain dengan /json/list) tidak boleh masuk cache. */
                if(strstr(lst,"\"type\"") && strstr(lst,"\"page\"") && port_alive(ports[i])) hit=ports[i];
                free(lst);
                if(hit>0) break;
            }
        }
        /* tutup sisa fd batch */
        for(int i=0;i<nf;i++) if(pfds[i].fd>=0) close(pfds[i].fd);
        if(hit>0) return hit;
    }
    return 0;
}

/* --- minimal websocket (RFC6455) client, text frames, masked (ws:// & wss://) --- */
static SSL *g_ws_ssl=NULL;

static int io_send(int fd, const void *buf, size_t n){
    if(g_ws_ssl) return SSL_write(g_ws_ssl,buf,(int)n)==(int)n ? 0 : -1;
    return send_all(fd,buf,n);
}
static ssize_t io_recv(int fd, void *buf, size_t n, int flags){
    if(g_ws_ssl) return SSL_read(g_ws_ssl,buf,(int)n);
    return recv(fd,buf,n,flags);
}
static ssize_t io_recv_all(int fd, void *buf, size_t n){
    size_t got=0;
    while(got<n){
        ssize_t r=io_recv(fd,(char*)buf+got,n-got,0);
        if(r<=0) return -1;
        got+=(size_t)r;
    }
    return (ssize_t)got;
}

static int remote_ws_connect(const char *host,int port,const char *path){
    int fd=connect_tcp(host,port,4000); if(fd<0) return -1;
    g_ws_ssl=NULL;
    if(port==8002){ /* Samsung remote control pakai TLS (wss) */
        SSL_CTX *ctx=SSL_CTX_new(TLS_client_method());
        if(!ctx){ close(fd); return -1; }
        SSL *ssl=SSL_new(ctx); SSL_CTX_free(ctx);
        if(!ssl){ close(fd); return -1; }
        SSL_set_fd(ssl,fd);
        if(SSL_connect(ssl)!=1){ SSL_free(ssl); close(fd); return -1; }
        g_ws_ssl=ssl;
    }
    const char *key="dGhlIHNhbXBsZSBub25jZQ==";
    char req[1200];
    snprintf(req,sizeof(req),
        "GET %s HTTP/1.1\r\n"
        "Host: %s:%d\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: %s\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "Origin: https://%s\r\n"
        "\r\n", path, host, port, key, host);
    if(io_send(fd,req,strlen(req))<0){ if(g_ws_ssl) SSL_free(g_ws_ssl); g_ws_ssl=NULL; close(fd); return -1; }
    char buf[4096]; size_t len=0;
    while(len+1<sizeof(buf)){
        ssize_t n=io_recv(fd,buf+len,sizeof(buf)-1-len,0);
        if(n<=0){ if(g_ws_ssl) SSL_free(g_ws_ssl); g_ws_ssl=NULL; close(fd); return -1; }
        len+=n; buf[len]=0;
        if(strstr(buf,"\r\n\r\n")) break;
    }
    if(!strstr(buf," 101 ")){ if(g_ws_ssl) SSL_free(g_ws_ssl); g_ws_ssl=NULL; close(fd); return -1; }
    return fd;
}

static void remote_ws_close(int fd){
    if(g_ws_ssl){ SSL_free(g_ws_ssl); g_ws_ssl=NULL; }
    if(fd>=0) close(fd);
}

static int ws_connect_url(const char *wsurl){
    g_ws_ssl=NULL;
    /* ws://host:port/path */
    if(strncmp(wsurl,"ws://",5)!=0) return -1;
    const char *h=wsurl+5; const char *slash=strchr(h,'/'); if(!slash) return -1;
    char hostport[128]; size_t hl=slash-h; if(hl>=sizeof(hostport)) return -1;
    memcpy(hostport,h,hl); hostport[hl]=0;
    char host[128]; int port=80;
    char *col=strchr(hostport,':');
    if(col){ *col=0; strncpy(host,hostport,sizeof(host)-1); host[sizeof(host)-1]=0; port=atoi(col+1); }
    else { strncpy(host,hostport,sizeof(host)-1); host[sizeof(host)-1]=0; }
    int fd=connect_tcp(host,port,3000); if(fd<0) return -1;
    const char *key="dGhlIHNhbXBsZSBub25jZQ=="; /* fixed is fine for local devtools */
    char req[1024];
    snprintf(req,sizeof(req),
        "GET %s HTTP/1.1\r\n"
        "Host: %s:%d\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: %s\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "Origin: http://%s\r\n"
        "\r\n", slash, host, port, key, host);
    if(send_all(fd,req,strlen(req))<0){ close(fd); return -1; }
    /* read response headers */
    char buf[4096]; size_t len=0;
    while(len+1<sizeof(buf)){
        ssize_t n=recv(fd,buf+len,sizeof(buf)-1-len,0); if(n<=0){ close(fd); return -1; }
        len+=n; buf[len]=0;
        if(strstr(buf,"\r\n\r\n")) break;
    }
    if(!strstr(buf," 101 ")) { close(fd); return -1; }
    return fd;
}

static int ws_send_text(int fd, const char *msg){
    size_t mlen=strlen(msg);
    unsigned char hdr[14]; size_t hlen=0;
    hdr[0]=0x81; /* FIN + text */
    if(mlen<126){ hdr[1]=0x80 | (unsigned char)mlen; hlen=2; }
    else if(mlen < 65536){ hdr[1]=0x80 | 126; hdr[2]=(mlen>>8)&0xff; hdr[3]=mlen&0xff; hlen=4; }
    else { hdr[1]=0x80 | 127; for(int i=0;i<8;i++) hdr[2+i]= (mlen >> (56-8*i)) & 0xff; hlen=10; }
    unsigned char mask[4] = {0x11,0x22,0x33,0x44};
    memcpy(hdr+hlen,mask,4); hlen+=4;
    if(io_send(fd,hdr,hlen)<0) return -1;
    unsigned char *payload=malloc(mlen); if(!payload) return -1;
    for(size_t i=0;i<mlen;i++) payload[i]=((unsigned char)msg[i]) ^ mask[i%4];
    int r=io_send(fd,payload,mlen); free(payload); return r;
}

#define WS_MAX_TEXT (8u*1024u*1024u)

static char *ws_recv_text(int fd, int timeout_ms){
    /* returns malloc'd payload (text) or NULL. Frame teks yang terfragmentasi
       dikumpulkan sampai FIN; frame kontrol (ping/pong/close) dibuang. */
    struct timeval tv; tv.tv_sec=timeout_ms/1000; tv.tv_usec=(timeout_ms%1000)*1000;
    setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv));
    char *acc=NULL; size_t alen=0; int fragmented=0;
    for(;;){
        unsigned char hdr[2];
        ssize_t n=io_recv_all(fd,hdr,2); if(n!=2){ free(acc); return NULL; }
        int fin=(hdr[0]&0x80)!=0; int op=hdr[0]&0x0f; int masked=(hdr[1]&0x80)!=0;
        unsigned long long plen = hdr[1]&0x7f;
        if(plen==126){ unsigned char ext[2]; if(io_recv_all(fd,ext,2)!=2){free(acc);return NULL;} plen=(ext[0]<<8)|ext[1]; }
        else if(plen==127){ unsigned char ext[8]; if(io_recv_all(fd,ext,8)!=8){free(acc);return NULL;} plen=0; for(int i=0;i<8;i++) plen=(plen<<8)|ext[i]; }
        unsigned char mkey[4]={0}; if(masked){ if(io_recv_all(fd,mkey,4)!=4){free(acc);return NULL;} }
        /* batasi ukuran: hindari alokasi liar dari header/ekstensi korup */
        if(plen > WS_MAX_TEXT || (size_t)plen + alen + 1 > WS_MAX_TEXT){ free(acc); return NULL; }
        char *payload=malloc((size_t)plen+1); if(!payload){ free(acc); return NULL; }
        size_t got=0; while(got<plen){ ssize_t r=io_recv(fd,payload+got,(size_t)plen-got,0); if(r<=0){ free(payload); free(acc); return NULL; } got+=r; }
        if(masked) for(size_t i=0;i<plen;i++) payload[i]^=mkey[i%4];
        payload[plen]=0;

        if(op==0x9){ free(payload); continue; }            /* ping: abaikan */
        if(op==0xA){ free(payload); continue; }            /* pong */
        if(op==0x8){ free(payload); free(acc); return NULL; } /* close */
        if(op==0x1){
            free(acc); acc=payload; alen=(size_t)plen; fragmented=!fin;
            if(!fragmented) return acc;
            continue;
        }
        if(op==0x0 && fragmented && acc){                  /* continuation frame */
            char *nb=realloc(acc,alen+(size_t)plen+1);
            if(!nb){ free(payload); free(acc); return NULL; }
            acc=nb; memcpy(acc+alen,payload,(size_t)plen); alen+=(size_t)plen; acc[alen]=0;
            free(payload); fragmented=!fin;
            if(!fragmented) return acc;
            continue;
        }
        free(payload);
        (void)fin;
    }
}

static int g_id=0;
static int get_port(void);

/* balasan CDP yang benar: punya "result" atau "error" DAN id persis sama.
   Event/console noise tidak punya "result", dan pencocokan substring bisa
   tertukar (id 1 vs id 12) -- keduanya dibuang di sini. */
static int cdp_response_matches(const char *r, int id){
    if(!r) return 0;
    if(!strstr(r,"\"result\"") && !strstr(r,"\"error\"")) return 0;
    const char *p=r;
    while((p=strstr(p,"\"id\""))!=NULL){
        p+=4; while(*p==' '||*p=='\t') p++;
        if(*p!=':') continue;
        p++; while(*p==' '||*p=='\t'||*p=='\n'||*p=='\r') p++;
        char *end=NULL; long v=strtol(p,&end,10);
        if(end!=p && v==(long)id && (*end==0||*end==','||*end=='}'||isspace((unsigned char)*end))) return 1;
    }
    return 0;
}

static char *cdp_call(int fd, const char *method, const char *params_json, int timeout_ms){
    char msg[65536];
    int id=++g_id;
    snprintf(msg,sizeof(msg),"{\"id\":%d,\"method\":\"%s\",\"params\":%s}", id, method, params_json?params_json:"{}");
    if(getenv("TVPLAY_TRACE")) TLOGF("[debug] send id=%d method=%s\n", id, method);
    if(ws_send_text(fd,msg)<0){ if(getenv("TVPLAY_TRACE")) TLOGF("[debug] send fail\n"); return NULL; }
    /* deadline absolut: event noise tidak boleh memperpanjang total tunggu */
    double deadline=now_ms()+(double)timeout_ms;
    int skipped=0;
    for(;;){
        double rem=deadline-now_ms();
        if(rem<=0) break;
        int wait=(rem>5000)?5000:(int)rem;
        if(wait<50) wait=50;
        char *r=ws_recv_text(fd,wait);
        if(!r){ if(getenv("TVPLAY_TRACE")) TLOGF("[debug] recv null (id=%d)\n", id); return NULL; }
        if(cdp_response_matches(r,id)) {
            if(getenv("TVPLAY_TRACE")) TLOGF("[debug] match id=%d\n", id);
            return r;
        }
        free(r);
        if(++skipped>512){ /* banjir event: jangan biarkan satu panggilan menggantung */
            if(getenv("TVPLAY_DEBUG")) TLOGF("[debug] too many events for id=%d\n", id);
            return NULL;
        }
    }
    if(getenv("TVPLAY_DEBUG")) TLOGF("[debug] no match for id=%d\n", id);
    return NULL;
}

static char *cdp_eval(int fd, const char *expr, int timeout_ms){
    /* build JSON params */
    /* escape expr */
    size_t el=strlen(expr);
    size_t cap=el*6 + 256;
    char *esc=malloc(cap); if(!esc) return NULL;
    size_t j=0;
    for(size_t i=0;i<el;i++){
        unsigned char c=(unsigned char)expr[i];
        if(c=='"'||c=='\\'){ esc[j++]='\\'; esc[j++]=c; }
        else if(c=='\n'){ esc[j++]='\\'; esc[j++]='n'; }
        else if(c=='\r'){ esc[j++]='\\'; esc[j++]='r'; }
        else if(c=='\t'){ esc[j++]='\\'; esc[j++]='t'; }
        else if(c<0x20){ char tmp[8]; snprintf(tmp,sizeof(tmp),"\\u%04x",c); size_t tl=strlen(tmp); memcpy(esc+j,tmp,tl); j+=tl; }
        else { esc[j++]=c; }
        if(j+16 > cap){ cap*=2; char *nb=realloc(esc,cap); if(!nb){free(esc);return NULL;} esc=nb; }
    }
    esc[j]=0;
    char *params=malloc(j+256); if(!params){free(esc);return NULL;}
    snprintf(params,j+256,"{\"expression\":\"%s\",\"returnByValue\":true,\"awaitPromise\":true}", esc);
    free(esc);
    char *r=cdp_call(fd,"Runtime.evaluate",params,timeout_ms);
    free(params);
    return r;
}

/* very small JSON string extractor: find "key":"value" or "key":number/bool/null */
static int json_get_string(const char *json, const char *key, char *out, size_t outsz){
    char needle[256]; snprintf(needle,sizeof(needle),"\"%s\"",key);
    const char *p=strstr(json,needle); if(!p) return 0;
    p=strchr(p+strlen(needle),':'); if(!p) return 0; p++;
    while(*p==' '||*p=='\t'||*p=='\n'||*p=='\r') p++;
    if(*p=='"'){
        p++; size_t i=0; while(*p && *p!='"' && i+1<outsz){
            if(*p=='\\' && p[1]){ p++;
                if(*p=='n') out[i++]='\n';
                else if(*p=='t') out[i++]='\t';
                else if(*p=='r') out[i++]='\r';
                else out[i++]=*p;
                p++;
            } else { out[i++]=*p++; }
        }
        out[i]=0; return 1;
    } else {
        /* number/bool/null */
        size_t i=0; while(*p && *p!=',' && *p!='}' && *p!=']' && !isspace((unsigned char)*p) && i+1<outsz){ out[i++]=*p++; }
        out[i]=0; return i>0;
    }
}

/* Pairing ulang lewat wss://:8002 (popup Allow/Izinkan di TV).
   Token baru disimpan ke /root/opencode/samsung_tv_token.json & config.env. */
static int pair_token(const char *host){
    time_t now=time(NULL);
    if(!getenv("TVPLAY_PAIR")){
        FILE *f=fopen(PAIR_COOLDOWN_PATH,"r");
        if(f){
            long t=0;
            if(fscanf(f,"%ld",&t)==1 && now-t<600){ fclose(f); return -1; }
            fclose(f);
        }
    }
    FILE *cf=fopen(PAIR_COOLDOWN_PATH,"w");
    if(cf){ fprintf(cf,"%ld\n",(long)now); fclose(cf); }
    int wait=120;
    const char *w=getenv("TV_PAIR_WAIT");
    if(w && atoi(w)>0) wait=atoi(w);
    fprintf(stderr,"[tvplay] token REST tidak valid -> minta pairing (tekan Allow/Izinkan di TV, maks %ds)\n",wait);
    time_t deadline=now+wait;
    /* name = base64("STB-arm64") */
    const char *path="/api/v2/channels/samsung.remote.control?name=U1RCLWFybTY0&kus=1";
    while(time(NULL)<deadline){
        int fd=remote_ws_connect(host,8002,path);
        if(fd>=0){
            for(int k=0;k<3 && time(NULL)<deadline;k++){
                char *msg=ws_recv_text(fd,2000);
                if(!msg) break;
                if(strstr(msg,"ms.channel.connect")){
                    char tok[256];
                    int have=json_get_string(msg,"token",tok,sizeof(tok));
                    free(msg);
                    remote_ws_close(fd);
                    if(have && *tok){
                        cfg_set("TV_TOKEN",tok);
                        write_token_file(host,tok);
                        fprintf(stderr,"[tvplay] token pairing tersimpan\n");
                        return 0;
                    }
                    return -1;
                }
                free(msg);
            }
            remote_ws_close(fd);
        }
        sleep_ms(400);
    }
    return -1;
}

static int power_state_rest(const char *host, char *out, size_t outsz){
    char *b=http_get_auth(host,8001,"/api/v2/",NULL);
    if(!b) return -1;
    int ok=json_get_string(b,"PowerState",out,outsz);
    free(b); return ok?0:-1;
}

/* Samsung REST memakai "standby" (kadang "" saat transisi) untuk kondisi mati,
   bukan "off". Cocokkan keduanya agar tvplay off tidak error palsu. */
static int power_matches(const char *st, int want_on){
    if(!st) return 0;
    if(want_on) return strcasecmp(st,"on")==0;
    return st[0]=='\0' || strcasecmp(st,"off")==0 ||
           strcasecmp(st,"standby")==0 || strcasecmp(st,"poweroff")==0;
}

/* tvplay on|off -> idempoten, REST PowerState + WS KEY_POWER (tanpa Python) */
static int cmd_power(int want_on){
    if(!safe_arg(TV_HOST)){ fprintf(stderr,"error: IP TV tidak valid: %s\n",TV_HOST?TV_HOST:""); return 1; }
    char cur[32]={0};
    if(power_state_rest(TV_HOST,cur,sizeof(cur))!=0){
        fprintf(stderr,"error: TV %s tidak merespons di port 8001\n",TV_HOST); return 1;
    }
    const char *target=want_on?"on":"off";
    if(power_matches(cur,want_on)){
        if(!g_quiet) printf("power=%s ok (sudah %s)\n",target,target);
        return 0;
    }
    char *tok=read_ws_token();
    if(!tok || !*tok || !safe_arg(tok)){
        if(pair_token(TV_HOST)!=0){
            fprintf(stderr,"error: token WS tidak ditemukan (jalankan pairing di TV)\n");
            free(tok); return 1;
        }
        free(tok); tok=read_token();
    }
    if(!tok || !safe_arg(tok)){ fprintf(stderr,"error: token WS tidak valid\n"); free(tok); return 1; }
    char path[1024];
    snprintf(path,sizeof(path),"/api/v2/channels/samsung.remote.control?name=U1RCLWFybTY0&token=%s&kus=1",tok);
    free(tok);
    int fd=remote_ws_connect(TV_HOST,8002,path);
    if(fd>=0){
        char *welcome=ws_recv_text(fd,1500); if(welcome) free(welcome);
        ws_send_text(fd,"{\"method\":\"ms.remote.control\",\"params\":{\"Cmd\":\"Click\",\"DataOfCmd\":\"KEY_POWER\",\"Option\":\"false\",\"TypeOfRemote\":\"SendRemoteKey\"}}");
        sleep_ms(400);
        remote_ws_close(fd);
    } else if(!g_quiet) fprintf(stderr,"warning: kirim KEY_POWER gagal\n");
    for(int i=0;i<40;i++){
        sleep_ms(500);
        char st[32]={0};
        if(power_state_rest(TV_HOST,st,sizeof(st))==0 && power_matches(st,want_on)){
            if(!g_quiet) printf("power=%s ok\n",target);
            return 0;
        }
    }
    fprintf(stderr,"error: state power tidak berubah ke %s\n",target);
    return 1;
}

static void utf8_append(char *o, size_t *n, size_t cap, unsigned int cp){
    if(cp<=0x7F){
        if(*n+2>=cap) return;
        o[(*n)++]=(char)cp;
    } else if(cp<=0x7FF){
        if(*n+3>=cap) return;
        o[(*n)++]=(char)(0xC0|(cp>>6));
        o[(*n)++]=(char)(0x80|(cp&0x3F));
    } else if(cp>=0xD800 && cp<=0xDFFF){
        /* lone surrogate: keep replacement to avoid invalid UTF-8 */
        if(*n+4>=cap) return;
        o[(*n)++]=(char)0xEF; o[(*n)++]=(char)0xBF; o[(*n)++]=(char)0xBD;
    } else if(cp<=0xFFFF){
        if(*n+4>=cap) return;
        o[(*n)++]=(char)(0xE0|(cp>>12));
        o[(*n)++]=(char)(0x80|((cp>>6)&0x3F));
        o[(*n)++]=(char)(0x80|(cp&0x3F));
    } else if(cp<=0x10FFFF){
        if(*n+5>=cap) return;
        o[(*n)++]=(char)(0xF0|(cp>>18));
        o[(*n)++]=(char)(0x80|((cp>>12)&0x3F));
        o[(*n)++]=(char)(0x80|((cp>>6)&0x3F));
        o[(*n)++]=(char)(0x80|(cp&0x3F));
    }
}

static int hex4(const char *p, unsigned int *out){
    unsigned int v=0;
    for(int k=0;k<4;k++){
        char c=p[k];
        if(!isxdigit((unsigned char)c)) return 0;
        v<<=4;
        if(c>='0'&&c<='9') v|=(unsigned)(c-'0');
        else if(c>='a'&&c<='f') v|=(unsigned)(10+c-'a');
        else v|=(unsigned)(10+c-'A');
    }
    *out=v;
    return 1;
}

static char *json_unescape_value_string(const char *json){
    /* extracts result.result.value which is a JSON-string containing our returned JSON */
    /* find "value":"..." at the deepest level of result */
    /* look for "value":" */
    const char *p=strstr(json,"\"value\""); if(!p) return NULL;
    p=strchr(p+7,':'); if(!p) return NULL; p++; while(*p==' '||*p=='\t'||*p=='\r'||*p=='\n') p++;
    if(*p!='"') {
        /* maybe not a string (number/bool/object) - return raw token */
        const char *s=p; size_t n=0; while(*p && *p!=',' && *p!='}' && *p!=']' && n<65535){p++;n++;}
        char *o=malloc(n+1); memcpy(o,s,n); o[n]=0; return o;
    }
    p++; /* inside string */
    size_t cap=4096,n=0; char *o=malloc(cap); if(!o) return NULL;
    while(*p && *p!='"'){
        char ch;
        if(*p=='\\' && p[1]){
            p++;
            switch(*p){
                case 'n': ch='\n'; break;
                case 't': ch='\t'; break;
                case 'r': ch='\r'; break;
                case '"': ch='"'; break;
                case '\\': ch='\\'; break;
                case 'u': {
                    unsigned int v=0;
                    if(hex4(p+1,&v)){
                        p+=5; /* points to char after last hex digit */
                        /* surrogate pair */
                        if(v>=0xD800 && v<=0xDBFF && p[0]=='\\' && p[1]=='u'){
                            unsigned int v2=0;
                            if(hex4(p+2,&v2) && v2>=0xDC00 && v2<=0xDFFF){
                                unsigned int cp = 0x10000u + (((v-0xD800u)<<10) | (v2-0xDC00u));
                                utf8_append(o,&n,cap,cp);
                                p+=6; /* consumed \uXXXX */
                                continue;
                            }
                        }
                        utf8_append(o,&n,cap,v);
                        continue;
                    }
                    ch='u';
                    break;
                }
                default: ch=*p; break;
            }
            p++; /* maju melewati karakter escape setelah diproses */
        } else { ch=*p++; goto store_plain; }
        if(n+2>=cap){ cap*=2; char *nb=realloc(o,cap); if(!nb){free(o);return NULL;} o=nb; }
        o[n++]=ch;
        continue;
        store_plain:
        if(n+2>=cap){ cap*=2; char *nb=realloc(o,cap); if(!nb){free(o);return NULL;} o=nb; }
        o[n++]=ch;
    }
    o[n]=0; return o;
}

static char *eval_value(int fd, const char *expr, int timeout_ms){
    char *r = cdp_eval(fd, expr, timeout_ms);
    if(getenv("TVPLAY_TRACE")) TLOGF("[debug] raw=%s\n", r?r:"(null)");
    if(!r) return NULL;
    /* check exception: fail-closed (jangan kembalikan JSON mentah sebagai hasil) */
    if(strstr(r,"\"exceptionDetails\"")){
        if(getenv("TVPLAY_TRACE")) TLOGF("[debug] exception, returning NULL\n");
        free(r);
        return NULL;
    }
    char *v=json_unescape_value_string(r);
    if(getenv("TVPLAY_TRACE")) TLOGF("[debug] val=%s\n", v?v:"(null)");
    free(r);
    return v; /* may be NULL */
}

static char *run_cmd_capture(const char *cmd){
    FILE *p=popen(cmd,"r"); if(!p) return NULL;
    size_t cap=65536,n=0; char *buf=malloc(cap); if(!buf){pclose(p);return NULL;}
    for(;;){
        if(n+4096>cap){ cap*=2; char *nb=realloc(buf,cap); if(!nb){free(buf);pclose(p);return NULL;} buf=nb; }
        size_t r=fread(buf+n,1,cap-n-1,p); if(r==0) break; n+=r;
    }
    buf[n]=0; pclose(p); return buf;
}

static int looks_like_video_id(const char *s){
    /* 11 chars, [A-Za-z0-9_-] */
    size_t n=strlen(s); if(n!=11) return 0;
    for(size_t i=0;i<n;i++){ char c=s[i]; if(!(isalnum((unsigned char)c)||c=='_'||c=='-')) return 0; }
    return 1;
}

static char *extract_video_id_from_url(const char *s){
    const char *p=strstr(s,"v=");
    if(p){ p+=2; char id[16]; int i=0; while(p[i] && p[i]!='&' && p[i]!=' ' && p[i]!='\n' && i<11){ id[i]=p[i]; i++; } id[i]=0; if(looks_like_video_id(id)) return strdup(id); }
    /* youtu.be/ */
    p=strstr(s,"youtu.be/"); if(p){ p+=9; char id[16]; int i=0; while(p[i] && p[i]!='?' && p[i]!='&' && p[i]!=' ' && p[i]!='\n' && i<11){ id[i]=p[i]; i++; } id[i]=0; if(looks_like_video_id(id)) return strdup(id); }
    return NULL;
}

static void url_encode(const char *in, char *out, size_t outsz){
    static const char *hex="0123456789ABCDEF";
    size_t j=0;
    for(size_t i=0; in[i] && j+4<outsz; i++){
        unsigned char c=(unsigned char)in[i];
        if(isalnum(c)||c=='-'||c=='_'||c=='.'||c=='~'){ out[j++]=c; }
        else if(c==' '){ out[j++]='+'; }
        else { out[j++]='%'; out[j++]=hex[c>>4]; out[j++]=hex[c&15]; }
    }
    out[j]=0;
}

#define SEARCH_CACHE_PATH "/root/tv/data/search_cache"
#define CACHE_TTL (30L*24*3600)
/* query yang id-nya diambil dari cache (dipakai untuk membuang entri basi
   kalau play gagal). Format file tetap: query<TAB>epoch<TAB>id. */
static char g_cache_used_for[1024]={0};

typedef struct { char q[512]; long ts; char id[16]; } cache_ent;

/* Muat cache: buang yang basi, gabungkan duplikat dengan menyimpan yang
   TERBARU. File lama bisa punya beberapa baris untuk query yang sama. */
static int cache_load_ents(cache_ent *e, int cap, long now){
    FILE *f=fopen(SEARCH_CACHE_PATH,"r"); if(!f) return 0;
    char line[1400]; int n=0;
    while(fgets(line,sizeof(line),f) && n<cap){
        char *t1=strchr(line,'\t'); if(!t1) continue;
        *t1=0;
        char *t2=strchr(t1+1,'\t'); if(!t2) continue;
        *t2=0;
        char *id=t2+1;
        char *eol=id+strlen(id); while(eol>id && (eol[-1]=='\n'||eol[-1]=='\r')) *--eol=0;
        long ts=atol(t1+1);
        if(ts<=0 || (now-ts)>=CACHE_TTL || !looks_like_video_id(id)) continue;
        if(strlen(line)>=sizeof(e[0].q)) continue;
        int found=-1;
        for(int i=0;i<n;i++) if(!strcmp(e[i].q,line)){ found=i; break; }
        if(found>=0 && e[found].ts>ts) continue;
        int k=(found>=0)?found:n;
        if(found<0) n++;
        snprintf(e[k].q,sizeof(e[k].q),"%s",line);
        e[k].ts=ts; snprintf(e[k].id,sizeof(e[k].id),"%s",id);
    }
    fclose(f); return n;
}

static int cache_lookup_query(const char *q, char *out, size_t outsz){
    static cache_ent ents[4096];
    int n=cache_load_ents(ents,4096,(long)time(NULL));
    for(int i=0;i<n;i++){
        if(!strcmp(ents[i].q,q)){
            strncpy(out,ents[i].id,outsz-1); out[outsz-1]=0;
            return 1;
        }
    }
    return 0;
}

/* Tulis ulang cache secara atomik: kompaksi + opsional buang query + tambah baru */
static void cache_rewrite(const char *drop_q, const char *add_q, const char *add_id){
    static cache_ent ents[4096];
    long now=(long)time(NULL);
    int n=cache_load_ents(ents,4096,now);
    const char *tmp=SEARCH_CACHE_PATH ".tmp";
    FILE *out=fopen(tmp,"w"); if(!out) return;
    for(int i=0;i<n;i++){
        if(drop_q && !strcmp(ents[i].q,drop_q)) continue;
        if(add_q && !strcmp(ents[i].q,add_q)) continue; /* ditulis ulang di bawah */
        fprintf(out,"%s\t%ld\t%s\n",ents[i].q,ents[i].ts,ents[i].id);
    }
    if(add_q && add_id && looks_like_video_id(add_id) && strlen(add_q)<512)
        fprintf(out,"%s\t%ld\t%s\n",add_q,now,add_id);
    if(fclose(out)==0 && rename(tmp,SEARCH_CACHE_PATH)!=0) unlink(tmp);
}
static void cache_store_query(const char *q, const char *id){
    if(!looks_like_video_id(id)) return;
    cache_rewrite(NULL,q,id);
}
static void cache_drop_query(const char *q){
    if(!q || !*q) return;
    cache_rewrite(q,NULL,NULL);
}

static char *resolve_query_to_id(const char *query){
    g_cache_used_for[0]=0;
    /* jika sudah id atau url, langsung */
    if(looks_like_video_id(query)) return strdup(query);
    char *from_url = extract_video_id_from_url(query);
    if(from_url) return from_url;

    /* hasil pencarian yang sama pernah dipakai (<30 hari) -> tanpa jaringan */
    {
        char cached[16];
        if(cache_lookup_query(query, cached, sizeof(cached))){
            if(getenv("TVPLAY_DEBUG")) TLOGF("[tvplay] cache hit: %s\n", cached);
            snprintf(g_cache_used_for,sizeof(g_cache_used_for),"%s",query);
            return strdup(cached);
        }
    }

    /* satu proses curl + parsing di C (tanpa pipe grep/sed/head) */
    char enc[1024]; url_encode(query, enc, sizeof(enc));
    char cmd[2048];
    snprintf(cmd,sizeof(cmd),
        "curl -sfL --max-time 8 --compressed -A 'Mozilla/5.0 (SMART-TV; LINUX; Tizen 10.0)' "
        "'https://www.youtube.com/results?search_query=%s&hl=id&persist_hl=1' 2>/dev/null", enc);
    char *out = run_cmd_capture(cmd);
    if(!out) return NULL;
    char *p=out;
    while((p=strstr(p,"\"videoId\":\""))!=NULL){
        p+=11;
        char id[16]; int i=0;
        while(p[i] && p[i]!='"' && i<11){ id[i]=p[i]; i++; }
        id[i]=0;
        if(looks_like_video_id(id)){
            cache_store_query(query, id);
            /* hasil baru juga ikut dibuang kalau play gagal */
            snprintf(g_cache_used_for,sizeof(g_cache_used_for),"%s",query);
            char *r=strdup(id); free(out); return r;
        }
    }
    free(out);
    return NULL;
}

/* Decode escape JSON (\uXXXX termasuk surrogate pair -> UTF-8) untuk judul oEmbed.
   Memakai helper yang sama dengan json_unescape_value_string supaya konsisten. */
static void json_unescape(const char *in, char *out, size_t outsz){
    if(!out || outsz==0) return;
    size_t j=0;
    for(size_t i=0; in[i] && j+1<outsz; i++){
        if(in[i]!='\\'){ out[j++]=in[i]; continue; }
        if(!in[i+1]) break;
        i++;
        if(in[i]=='u'){
            unsigned int v=0;
            if(hex4(in+i+1,&v)){
                i+=4;
                if(v>=0xD800 && v<=0xDBFF && in[i+1]=='\\' && in[i+2]=='u'){
                    unsigned int v2=0;
                    if(hex4(in+i+3,&v2) && v2>=0xDC00 && v2<=0xDFFF){
                        unsigned int cp=0x10000u+(((v-0xD800u)<<10)|(v2-0xDC00u));
                        utf8_append(out,&j,outsz,cp);
                        i+=6;
                        continue;
                    }
                }
                utf8_append(out,&j,outsz,v);
                continue;
            }
            out[j++]='u';
        } else if(in[i]=='n' || in[i]=='t' || in[i]=='r'){ out[j++]=' '; }
        else { if(j+1<outsz) out[j++]=in[i]; }
    }
    out[j]=0;
}

/* Judul video dari oEmbed (dipakai supaya input berupa videoId/URL tetap bisa
   dibuka lewat pencarian -> tanpa reload halaman/splash). */
static char *fetch_video_title(const char *id){
    if(!looks_like_video_id(id)) return NULL;
    char cmd[640];
    snprintf(cmd,sizeof(cmd),
        "curl -sfL --max-time 8 -A 'Mozilla/5.0 (SMART-TV; LINUX; Tizen 10.0)' "
        "'https://www.youtube.com/oembed?format=json&url=https%%3A%%2F%%2Fwww.youtube.com%%2Fwatch%%3Fv%%3D%s' 2>/dev/null",
        id);
    char *out=run_cmd_capture(cmd);
    if(!out) return NULL;
    char *p=strstr(out,"\"title\":\"");
    if(!p){ free(out); return NULL; }
    p+=9;
    char raw[512]; size_t j=0;
    for(; *p && *p!='"' && j<sizeof(raw)-8; p++){
        if(*p=='\\' && p[1]) raw[j++]=*p++;
        raw[j++]=*p;
    }
    raw[j]=0; free(out);
    char dec[512];
    json_unescape(raw,dec,sizeof(dec));
    char *t=dec; while(*t==' ') t++;
    size_t n=strlen(t); while(n && t[n-1]==' ') t[--n]=0;
    if(!*t) return NULL;
    return strdup(t);
}

/* Normalisasi satu karakter (UTF-8): ASCII -> huruf kecil; aksara Latin-1
   umum (é, ñ, ü, ...) -> ascii agar bisa diketik papan tombol TV; karakter non-
   Latin dipertahankan apa adanya (jangan diubah jadi '?' / dibuang). Return:
   jumlah byte input yang dipakai. */
static int fold_char(const char *p, char *out, size_t outsz){
    unsigned char c=(unsigned char)p[0];
    if(c<0x80){
        if(!outsz) return 0;
        out[0]=(char)(isalpha(c)?tolower(c):c);
        return 1;
    }
    int il = (c&0xE0)==0xC0 ? 2 : ((c&0xF0)==0xE0 ? 3 : ((c&0xF8)==0xF0 ? 4 : 1));
    if(il==2 && c==0xC3){
        unsigned int cp=0xC0u+((unsigned int)((unsigned char)p[1])&0x3Fu);
        int a=0;
        switch(cp){
            case 0xC0: case 0xC1: case 0xC2: case 0xC3: case 0xC4: case 0xC5:
            case 0xE0: case 0xE1: case 0xE2: case 0xE3: case 0xE4: case 0xE5: a='a'; break;
            case 0xC7: case 0xE7: a='c'; break;
            case 0xC8: case 0xC9: case 0xCA: case 0xCB:
            case 0xE8: case 0xE9: case 0xEA: case 0xEB: a='e'; break;
            case 0xCC: case 0xCD: case 0xCE: case 0xCF:
            case 0xEC: case 0xED: case 0xEE: case 0xEF: a='i'; break;
            case 0xD1: case 0xF1: a='n'; break;
            case 0xD2: case 0xD3: case 0xD4: case 0xD5: case 0xD6:
            case 0xF2: case 0xF3: case 0xF4: case 0xF5: case 0xF6: a='o'; break;
            case 0xD9: case 0xDA: case 0xDB: case 0xDC:
            case 0xF9: case 0xFA: case 0xFB: case 0xFC: a='u'; break;
            case 0xDD: case 0xFD: case 0xFF: a='y'; break;
            default: break;
        }
        if(a){ out[0]=(char)a; return 2; }
    }
    if((size_t)il>outsz) il=(int)outsz;
    if(il>0) memcpy(out,p,(size_t)il);
    return il;
}

/* Ringkas judul oEmbed jadi teks pencarian pendek: buang bagian dalam kurung
   (mis. "(Official Video) (4K Remaster)"), sisakan huruf/angka/spasi saja dan
   potong di batas kata. Tujuannya supaya ketikan di keyboard TV tidak panjang. */
static void title_to_query(const char *t, char *out, size_t cap){
    char tmp[512]; size_t j=0; int depth=0;
    for(const char *p=t; *p && j<sizeof(tmp)-1; p++){
        if(*p=='(' || *p=='['){ depth++; continue; }
        if(*p==')' || *p==']'){ if(depth) depth--; continue; }
        if(depth) continue;
        tmp[j++]=*p;
    }
    tmp[j]=0;
    char norm[512]; size_t n=0; int sp=1;
    for(const char *p=tmp; *p; ){
        char f[8]; int used=fold_char(p,f,sizeof(f));
        if(used<=0) break;
        for(int k=0;k<used;k++){
            unsigned char c=(unsigned char)f[k];
            if(c>=0x80 || isalnum(c)){ if(n+1<sizeof(norm)){ norm[n++]=f[k]; sp=0; } }
            else if(!sp){ if(n+1<sizeof(norm)){ norm[n++]=' '; sp=1; } }
        }
        p+=used;
    }
    while(n && norm[n-1]==' ') n--;
    if(n>48){
        size_t cut=48;
        while(cut && norm[cut-1]!=' ') cut--;
        if(cut==0) cut=48;
        n=cut;
        while(n && norm[n-1]==' ') n--;
    }
    norm[n]=0;
    snprintf(out,cap,"%s",norm);
}

static void sleep_ms(int ms){ struct timespec ts; ts.tv_sec=ms/1000; ts.tv_nsec=(ms%1000)*1000000L; nanosleep(&ts,NULL); }

typedef struct {
    char vid[64];
    char title[256];
    char vis[24];
    double t, dur;
    int paused;   /* -1 unknown, 1 paused, 0 playing */
    int rs;       /* video.readyState */
    int loop;     /* -1 unknown */
    long frames;  /* video.getVideoPlaybackQuality().totalVideoFrames, -1 unknown */
    char hash[96];/* location.hash; halaman watch berisi "watch", beranda "#/" */
    int muted;    /* video.muted: preview thumbnail di beranda = true, -1 unknown */
    int wt;       /* 1 = elemen YTLR-WATCH ada di layar, 0 = tidak, -1 unknown */
} pstate;

/* satu roundtrip CDP: visibilitas webview + status player + loop */
/* open_watch terakhir memakai reload halaman? (reload -> perlu cek layer video) */
static int g_last_open_reload = 0;

static int json_ok(const char *r){
    if(!r) return 0;
    if(strstr(r,"exceptionDetails")) return 0;
    if(strstr(r,"\"err\"")) return 0;
    const char *p=strstr(r,"\"ok\"");
    if(!p) return 0;
    p=strchr(p+4,':');
    if(!p) return 0;
    p++;
    while(*p==' '||*p=='\t'||*p=='\r'||*p=='\n') p++;
    return strncmp(p,"true",4)==0;
}

static int read_state(int fd, pstate *s){
    if(!s) return -1;
    memset(s,0,sizeof(*s));
    s->paused=-1; s->loop=-1; s->rs=-1; s->frames=-1; s->muted=-1; s->wt=-1;
    const char *expr =
        "(function(){try{"
        "var g=" PLAYER_JS ";"
        "var o={vid:'',t:0,dur:0,paused:null,title:'',vis:(document.visibilityState||''),rs:-1,loop:null,hash:(location.hash||''),muted:null};"
        "var v=document.querySelector('video'); if(v){o.rs=v.readyState;"
        "  try{o.muted=!!v.muted;}catch(e){}"
        "  try{if(isFinite(v.currentTime)) o.t=v.currentTime;}catch(e){}"
        "  try{if(isFinite(v.duration)&&v.duration>0) o.dur=v.duration;}catch(e){}"
        "  try{o.paused=!!v.paused;}catch(e){}"
        "  try{var q=v.getVideoPlaybackQuality&&v.getVideoPlaybackQuality(); if(q) o.f=q.totalVideoFrames;}catch(e){}}"
        "o.f=(typeof o.f==='number')?o.f:-1;"
        "if(g){"
        "  try{var vd=g.getVideoData&&g.getVideoData(); if(vd&&vd.video_id) o.vid=vd.video_id; if(vd&&vd.title) o.title=vd.title;}catch(e){}"
        "  try{if(g.getCurrentTime){var gt=g.getCurrentTime(); if(isFinite(gt)&&gt>=0 && (gt>0||o.t<=0)) o.t=gt;}}catch(e){}"
        "  try{if(g.getDuration){var gd=g.getDuration(); if(isFinite(gd)&&gd>0) o.dur=gd;}}catch(e){}"
        "  try{if(g.getPlayerState){var ps=g.getPlayerState(); if(ps===1) o.paused=false; else if(ps===2||ps===0||ps===5) o.paused=true;}}catch(e){}"
        "  try{if(g.getLoopVideo) o.loop=!!g.getLoopVideo();}catch(e){}"
        "}"
        "try{if(o.loop===null){var _vl=document.querySelector('video'); if(_vl) o.loop=!!_vl.loop;}}catch(e){}"
        "if(!o.title){try{o.title=(document.title||'').slice(0,200);}catch(e){}"
        "  if(o.title==='YouTube') o.title='';"
        "}"
        "if(!o.vid){try{var u=new URL(location.href); o.vid=u.searchParams.get('v')||'';}catch(e){}}"
        "if(!o.vid){try{var m=(location.hash||'').match(/[?&]v=([^&]+)/); if(m) o.vid=decodeURIComponent(m[1]);}catch(e){}}"
        "try{var cx=Math.floor((window.innerWidth||1920)/2),cy=Math.floor((window.innerHeight||1080)/2);"
        "var es=document.elementsFromPoint(cx,cy),wt=0;"
        "for(var i=0;i<es.length;i++){var tn=(es[i].tagName||'');if(tn.indexOf('YTLR-WATCH')===0){wt=1;break;}}"
        "o.wt=wt;}catch(e){o.wt=null;}"
        "return JSON.stringify(o);"
        "}catch(e){return JSON.stringify({err:String(e).slice(0,120)});}})()";
    char *v = eval_value(fd, expr, 4000);
    TMARK("read_state");
    /* retry sekali kalau eval gagal / payload error (CDP timeout/transient) */
    if(!v || strstr(v,"\"err\"")){
        if(v) free(v);
        sleep_ms(150);
        v = eval_value(fd, expr, 4000);
    }
    if(!v) return -1;
    /* payload error dari JS bukan status: jangan dibaca sebagai state all-zero */
    if(strstr(v,"\"err\"")){ free(v); return -1; }
    char tmp[512];
    if(json_get_string(v,"vid",tmp,sizeof(tmp))){ strncpy(s->vid,tmp,sizeof(s->vid)-1); }
    if(json_get_string(v,"title",tmp,sizeof(tmp))){ strncpy(s->title,tmp,sizeof(s->title)-1); }
    if(json_get_string(v,"vis",tmp,sizeof(tmp))){ strncpy(s->vis,tmp,sizeof(s->vis)-1); }
    if(json_get_string(v,"t",tmp,sizeof(tmp))) s->t=atof(tmp);
    if(json_get_string(v,"dur",tmp,sizeof(tmp))) s->dur=atof(tmp);
    if(json_get_string(v,"paused",tmp,sizeof(tmp))){ if(!strcmp(tmp,"true")) s->paused=1; else if(!strcmp(tmp,"false")) s->paused=0; }
    if(json_get_string(v,"rs",tmp,sizeof(tmp))) s->rs=atoi(tmp);
    if(json_get_string(v,"loop",tmp,sizeof(tmp))){ if(!strcmp(tmp,"true")) s->loop=1; else if(!strcmp(tmp,"false")) s->loop=0; }
    if(json_get_string(v,"f",tmp,sizeof(tmp))) s->frames=atol(tmp);
    if(json_get_string(v,"hash",tmp,sizeof(tmp))){ strncpy(s->hash,tmp,sizeof(s->hash)-1); }
    if(json_get_string(v,"muted",tmp,sizeof(tmp))){ if(!strcmp(tmp,"true")) s->muted=1; else if(!strcmp(tmp,"false")) s->muted=0; }
    if(json_get_string(v,"wt",tmp,sizeof(tmp))){ if(!strcmp(tmp,"true")||!strcmp(tmp,"1")) s->wt=1; else if(!strcmp(tmp,"false")||!strcmp(tmp,"0")) s->wt=0; }
    free(v);
    return 0;
}

/* Apakah gambar video benar-benar tersaji ke layar?
   Saat layer video Tizen tidak terpasang (gejala: layar hitam, audio jalan)
   Chrome hanya menyajikan ~0-6 frame video per detik, sementara saat normal
   ~24-60 fps. Ini sinyal yang bisa dipercaya, bukan sekadar fps diagnostik. */
static int plane_visible(int fd, double *pos){
    pstate a,b; memset(&a,0,sizeof(a)); memset(&b,0,sizeof(b));
    if(read_state(fd,&a)<0) return -1;
    sleep_ms(800);
    if(read_state(fd,&b)<0) return -1;
    if(pos) *pos=b.t;
    if(a.frames<0 || b.frames<0) return -1;
    if(b.t-a.t < 0.2) return -1;              /* tidak sedang memutar */
    double rate=(double)(b.frames-a.frames)/(b.t-a.t);
    if(rate>=20.0) return 1;                  /* gambar tampil */
    if(rate<8.0)  return 0;                   /* gambar tidak tampil */
    return -2;                                /* meragukan */
}

/* halaman player sebenarnya (bukan beranda/preview): hash berisi "watch" */
/* Pengguna menekan BACK dari player. Pemutaran yang dimulai lewat API player
   (loadVideoById dari luar UI) tidak dihentikan oleh YouTube TV saat route watch
   ditinggalkan: audio dipindah ke latar belakang dan terus berbunyi di beranda.
   Penjaga berikut menghentikan pemutaran begitu hash bukan route watch lagi.
   Murni JS di dalam halaman (bukan daemon/proses) dan hilang saat halaman reload. */
static void install_back_guard(int fd){
    static const char *js =
        "(function(){if(window.__tvpl)return 'y';"
        "var s=function(){if((location.hash||'').indexOf('watch')>=0)return;"
        "try{var g=" PLAYER_JS ";"
        "if(g){if(g.pauseVideo)g.pauseVideo();if(g.stopVideo)g.stopVideo();}}catch(e){}"
        "var v=document.querySelectorAll('video');"
        "for(var i=0;i<v.length;i++){try{v[i].pause();}catch(e){}}}"
        ";window.__tvpl=s;window.addEventListener('hashchange',s);"
        "window.addEventListener('popstate',s);return 'ok';})()";
    char *r=eval_value(fd,js,1500);
    if(r) free(r);
}

static int on_watch(const pstate *s){ return s && strstr(s->hash,"watch")!=NULL; }

/* route watch DAN elemen YTLR-WATCH benar-benar terpasang di layar */
static int watch_visible(const pstate *s){ return on_watch(s) && s->wt!=0; }

/* Video pendek (klip beberapa detik) bukan iklan/preroll: durasi kecil tidak
   boleh dianggap gagal selama route watch benar, video cocok, tidak paused,
   dan pemutar jelas siap/berjalan. Dulu dur>60 dipakai untuk membedakan preview
   thumbnail di beranda, padahal preview sudah tertutup oleh on_watch + muted. */
static int dur_valid(double d){ return d>1.0; }
static int playing_short(const pstate *s, const char *id){
    return watch_visible(s) && !strcmp(s->vid,id) && dur_valid(s->dur) &&
           s->paused==0 && s->muted!=1 && (s->rs>=2 || s->t>0.2);
}

static int get_status(int fd, char *vid, size_t vidsz, double *t, double *dur, int *paused, char *title, size_t titlesz){
    pstate s;
    if(read_state(fd,&s)<0) return -1;
    if(vid && vidsz){ strncpy(vid,s.vid,vidsz-1); vid[vidsz-1]=0; }
    if(title && titlesz){ strncpy(title,s.title,titlesz-1); title[titlesz-1]=0; }
    if(t) *t=s.t;
    if(dur) *dur=s.dur;
    if(paused) *paused=s.paused;
    return 0;
}

static int recover_reload(int fd, const char *id);   /* fwd: dipakai cmd_play */
static int try_confirm_play(int fd);                  /* fwd: dialog "Ya, putar" */
static int recover_foreground(int *fdp, int *portp, const char *id, double pos);
static int load_at(int fd, const char *id, double pos);   /* fwd: load tanpa relaunch */
static int open_watch(int fd, const char *id, double pos, int quick); /* fwd: buka halaman watch via reload */

static char *read_token(void){
    FILE *f=fopen(TOKEN_PATH,"r"); if(!f) return NULL;
    fseek(f,0,SEEK_END); long n=ftell(f); if(n<=0||n>65536){fclose(f);return NULL;} fseek(f,0,SEEK_SET);
    char *buf=malloc(n+1); if(!buf){fclose(f);return NULL;}
    fread(buf,1,n,f); buf[n]=0; fclose(f);
    char tmp[1024]; if(json_get_string(buf,"token",tmp,sizeof(tmp))){ free(buf); return strdup(tmp); }
    free(buf); return NULL;
}

static int launch_tizenbrew(void){
    char *tok = read_token();
    if(!tok){ TLOGF("[tvplay] token REST tidak terbaca (%s)\n", TOKEN_PATH); return -1; }
    char auth[1200]; snprintf(auth,sizeof(auth),"Bearer %s", tok);
    char path[256]; snprintf(path,sizeof(path),"/api/v2/applications/%s", APP_ID);
    int r = http_post(TV_HOST, 8001, path, auth);
    if(r==-2){ /* 401: token hangus (mis. duid TV berubah) -> minta pairing lalu retry */
        if(pair_token(TV_HOST)==0){
            free(tok); tok=read_token();
            if(tok){ snprintf(auth,sizeof(auth),"Bearer %s", tok); r=http_post(TV_HOST,8001,path,auth); }
        }
    }
    free(tok);
    if(r==0){ TLOGF("[tvplay] luncurkan TizenBrew (REST)\n"); return 0; }
    TLOGF("[tvplay] gagal luncurkan TizenBrew (http %d)\n", r);
    return -1;
}

/* status tampil app menurut REST TV.
   1 = visible, 0 = running tapi di background (mis. layar Beranda), -1 = tidak diketahui */
static int app_visible_rest(void){
    char *tok = read_token();
    if(!tok) return -1;
    char auth[1200]; snprintf(auth,sizeof(auth),"Bearer %s", tok); free(tok);
    char path[256]; snprintf(path,sizeof(path),"/api/v2/applications/%s", APP_ID);
    char *body = http_get_auth(TV_HOST, 8001, path, auth);
    if(!body) return -1;
    int running=0, visible=0, known=0;
    const char *r=strstr(body,"\"running\":");
    if(r){ running = (strncmp(r+10,"true",4)==0); known=1; }
    const char *v=strstr(body,"\"visible\":");
    if(v){ visible = (strncmp(v+10,"true",4)==0); known=1; }
    free(body);
    if(!known || !running) return -1;
    return visible ? 1 : 0;
}

/* 1 = app sedang jalan, 0 = tidak jalan, -1 = tidak diketahui */
static int app_running_rest(void){
    char *tok = read_token();
    if(!tok) return -1;
    char auth[1200]; snprintf(auth,sizeof(auth),"Bearer %s", tok); free(tok);
    char path[256]; snprintf(path,sizeof(path),"/api/v2/applications/%s", APP_ID);
    char *body = http_get_auth(TV_HOST, 8001, path, auth);
    if(!body) return -1;
    const char *r=strstr(body,"\"running\":");
    int v=-1;
    if(r) v = (strncmp(r+10,"true",4)==0) ? 1 : 0;
    free(body);
    return v;
}

static int ws_has_youtube(int port){
    char *lst=http_get(TV_HOST,port,"/json/list"); if(!lst) return 0;
    int ok = (strstr(lst,"youtube.com")!=NULL && strstr(lst,"\"page\"")!=NULL);
    free(lst); return ok;
}

static int wait_for_port(int timeout_sec){
    time_t end=time(NULL)+timeout_sec;
    int tick=0;
    while(time(NULL) < end){
        int p = read_cache_port();
        if(p>0 && port_alive(p)) return p;
        /* cached port dicek tiap tick (murah); full scan 20x lebih jarang */
        if((tick%25)==0){
            p = scan_for_port();
            if(p>0){ write_cache_port(p); return p; }
        }
        tick++;
        sleep_ms(200);
    }
    return 0;
}

static const char *g_tap_site="?";
static void cdp_tap(int fd, int x, int y){
    if(getenv("TVPLAY_DEBUG"))
        fprintf(stderr,"[tap] %s %d,%d\n", g_tap_site, x, y);
    char p[256];
    snprintf(p,sizeof(p),"{\"x\":%d,\"y\":%d,\"button\":\"left\",\"clickCount\":1,\"buttons\":0,\"type\":\"mouseMoved\"}",x,y);
    char *r=cdp_call(fd,"Input.dispatchMouseEvent",p,5000); if(r) free(r);
    snprintf(p,sizeof(p),"{\"x\":%d,\"y\":%d,\"button\":\"left\",\"clickCount\":1,\"buttons\":1,\"type\":\"mousePressed\"}",x,y);
    r=cdp_call(fd,"Input.dispatchMouseEvent",p,5000); if(r) free(r);
    snprintf(p,sizeof(p),"{\"x\":%d,\"y\":%d,\"button\":\"left\",\"clickCount\":0,\"buttons\":0,\"type\":\"mouseReleased\"}",x,y);
    r=cdp_call(fd,"Input.dispatchMouseEvent",p,5000); if(r) free(r);
}

/* ketuk cepat (tanpa mouseMoved): cukup press+release di koordinat */
static void cdp_send_only(int fd, const char *method, const char *params_json){
    char msg[512];
    g_id++;
    snprintf(msg,sizeof(msg),"{\"id\":%d,\"method\":\"%s\",\"params\":%s}", g_id, method, params_json?params_json:"{}");
    ws_send_text(fd,msg);   /* balasan diabaikan: dibuang saat pembacaan berikutnya */
}
/* tap cepat: event mouse dikirim tanpa menunggu balasan (dipakai saat mengetik) */
static void cdp_tap_send(int fd, int x, int y){
    char p[256];
    snprintf(p,sizeof(p),"{\"x\":%d,\"y\":%d,\"button\":\"left\",\"clickCount\":1,\"buttons\":1,\"type\":\"mousePressed\"}",x,y);
    cdp_send_only(fd,"Input.dispatchMouseEvent",p);
    snprintf(p,sizeof(p),"{\"x\":%d,\"y\":%d,\"button\":\"left\",\"clickCount\":0,\"buttons\":0,\"type\":\"mouseReleased\"}",x,y);
    cdp_send_only(fd,"Input.dispatchMouseEvent",p);
}
static void cdp_tap_fast(int fd, int x, int y){
    char p[256];
    snprintf(p,sizeof(p),"{\"x\":%d,\"y\":%d,\"button\":\"left\",\"clickCount\":1,\"buttons\":1,\"type\":\"mousePressed\"}",x,y);
    char *r=cdp_call(fd,"Input.dispatchMouseEvent",p,5000); if(r) free(r);
    snprintf(p,sizeof(p),"{\"x\":%d,\"y\":%d,\"button\":\"left\",\"clickCount\":0,\"buttons\":0,\"type\":\"mouseReleased\"}",x,y);
    r=cdp_call(fd,"Input.dispatchMouseEvent",p,5000); if(r) free(r);
}

static int wait_for_player_api(int fd, int timeout_ms){
    /* deadline absolut: eval yang lambat tidak boleh menambah total tunggu */
    double deadline=now_ms()+(double)timeout_ms;
    while(now_ms()<deadline){
        double rem=deadline-now_ms();
        int budget=(rem>5000)?5000:(int)rem;
        if(budget<100) break;
        char *v = eval_value(fd, "(function(){var g=" PLAYER_JS "; return (g&&typeof g.loadVideoById==='function')?'1':'0';})()", budget);
        int ok = (v && strcmp(v,"1")==0);
        if(v) free(v);
        if(ok) return 1;
        rem=deadline-now_ms(); if(rem<=0) break;
        sleep_ms(rem>500?500:(int)rem);
    }
    return 0;
}

/* cari kartu modul (mis. TizenTube) di UI TizenBrew lalu klik; 1=klik, 0=tidak ada, -1=error */
static int click_module_card(int fd, const char *name){
    char js[1400];
    snprintf(js,sizeof(js),
        "(function(){var all=document.querySelectorAll('*'),best=null;"
        "for(var i=0;i<all.length;i++){var e=all[i],t=(e.textContent||'').replace(/\\s+/g,' ').trim();"
        "if(t.indexOf('%s')<0) continue; var r=e.getBoundingClientRect(); if(r.width<20||r.height<10) continue;"
        "if(!best||(r.width*r.height)<best.area){best={area:r.width*r.height,x:Math.round(r.left+r.width/2),y:Math.round(r.top+r.height/2),t:t.slice(0,40)};}}"
        "return best?JSON.stringify(best):'';})()", name);
    char *card = eval_value(fd, js, 3000);
    if(!card || !*card || strcmp(card,"null")==0){ if(card) free(card); return 0; }
    const char *px=strstr(card,"\"x\":"); const char *py=strstr(card,"\"y\":");
    int x=px?atoi(px+4):0, y=py?atoi(py+4):0;
    if(x>0 && y>0){
        TLOGF("[tvplay] klik kartu %s (%d,%d)\n", name, x, y);
        cdp_tap(fd,x,y);
        free(card);
        return 1;
    }
    TLOGF("[tvplay] kartu %s ada tapi koordinat invalid: %s\n", name, card);
    free(card);
    return -1;
}

static int ensure_youtube_page(int *fd_inout){
    int fd=*fd_inout;
    char *href = eval_value(fd, "location.href||''", 3000);
    if(href && strstr(href,"youtube.com")){ free(href); return 0; }
    if(href) free(href);

    /* UI TizenBrew bisa butuh beberapa detik sampai kartu modul ter-render:
       poll kartu (bukan cek sekali), klik begitu ketemu */
    int clicked=0;
    for(int i=0;i<50;i++){
        href = eval_value(fd, "location.href||''", 3000);
        if(href && strstr(href,"youtube.com")){ free(href); return 0; }
        if(href) free(href);
        int r=click_module_card(fd,"TizenTube");
        if(r==1){ clicked=1; break; }
        if(i==0) TLOGF("[tvplay] kartu TizenTube belum ada, tunggu render...\n");
        sleep_ms(300);
    }
    if(!clicked) TLOGF("[tvplay] kartu TizenTube tidak ditemukan setelah 15s\n");

    /* tunggu target youtube muncul di port yang sama */
    int port = read_cache_port();
    if(port<=0) port = get_port();
    TLOGF("[tvplay] menunggu modul YouTube aktif...\n");
    for(int i=0;i<120;i++){
        sleep_ms(250);
        if(port>0 && ws_has_youtube(port)){
            TLOGF("[tvplay] modul YouTube aktif\n");
            /* fd lama tidak boleh dipakai caller lagi (target page berganti) */
            close(fd); *fd_inout=-1;
            char *ws = find_ws_url(port);
            if(!ws) return -1;
            int nfd = ws_connect_url(ws); free(ws);
            if(nfd<0) return -1;         /* *fd_inout tetap -1: caller harus reconnect */
            *fd_inout = nfd;
            wait_for_player_api(nfd, 8000);
            return 0;
        }
        int p2=get_port(); if(p2>0) port=p2;
    }
    TLOGF("[tvplay] timeout menunggu modul YouTube\n");
    return -1;
}

static int g_port=0;

static int get_port(void){
    if(g_port>0 && port_alive(g_port)) return g_port;
    int p=read_cache_port();
    if(p>0 && port_alive(p)){ g_port=p; return p; }
    p=scan_for_port();
    if(p>0){ write_cache_port(p); g_port=p; return p; }
    return 0;
}

static int reconnect_cdp(int *fdp, int *portp){
    if(*fdp>=0){ close(*fdp); *fdp=-1; }
    int port=get_port();
    if(port<=0 && portp && *portp>0) port=*portp;
    if(port<=0) return -1;
    char *ws=find_ws_url(port);
    if(!ws) return -1;
    int fd=ws_connect_url(ws); free(ws);
    if(fd<0) return -1;
    *fdp=fd; if(portp) *portp=port;
    return 0;
}

static int connect_cdp(int auto_launch){
    TMARK("start");
    int port=get_port();
    TMARK("get_port");
    if(port<=0){
        if(!auto_launch){
            fprintf(stderr,"error: port CDP tidak ditemukan (TizenBrew/YouTube belum jalan?)\n");
            return -1;
        }
        TLOGF("[tvplay] port CDP tidak ditemukan, mencoba nyalakan TizenBrew...\n");
        if(launch_tizenbrew()!=0){
            fprintf(stderr,"error: gagal menyalakan TizenBrew\n");
            return -1;
        }
        TLOGF("[tvplay] menunggu CDP muncul...\n");
        port = wait_for_port(45);
        if(port<=0){ fprintf(stderr,"error: CDP tidak muncul setelah launch TizenBrew\n"); return -1; }
        g_port=port;
        TLOGF("[tvplay] CDP port %d siap\n", port);
    }
    char *ws=find_ws_url(port);
    TMARK("find_ws_url");
    if(!ws){
        port=scan_for_port();
        if(port>0){ write_cache_port(port); g_port=port; ws=find_ws_url(port); }
    }
    if(!ws && auto_launch){
        /* app mungkin sedang boot: poll cepat, bukan sleep 2s tetap */
        TLOGF("[tvplay] target page belum ada, menunggu...\n");
        for(int i=0;i<60 && !ws;i++){
            sleep_ms(250);
            int p=get_port(); if(p>0) ws=find_ws_url(p);
        }
    }
    if(!ws){ fprintf(stderr,"error: target page CDP tidak ditemukan\n"); return -1; }
    int fd=ws_connect_url(ws);
    if(fd<0){
        /* target bisa basi (page baru reload/restart): coba ulang, lalu rescan port */
        for(int i=0;i<6 && fd<0;i++){
            sleep_ms(250);
            int p=get_port(); if(p<=0) break;
            char *w2=find_ws_url(p); if(!w2) continue;
            fd=ws_connect_url(w2); free(w2);
        }
        if(fd<0){
            int p2=scan_for_port();
            if(p2>0){ write_cache_port(p2); g_port=p2;
                char *w3=find_ws_url(p2);
                if(w3){ fd=ws_connect_url(w3); free(w3); }
            }
        }
        if(fd<0){ fprintf(stderr,"error: gagal konek CDP ws %s\n",ws); free(ws); return -1; }
    }
    free(ws);
    TMARK("ws_connect");
    return fd;
}

/* 1=visible, 0=hidden, -1=gagal eval (ws mati) */
static int page_visible_try(int fd){
    char *v=eval_value(fd,"document.visibilityState||''",1500);
    if(!v) return -1;
    int vis = (strcmp(v,"visible")==0);
    free(v);
    return vis;
}

/* kalau webview hidden ATAU app di background (layar Beranda, audio tetap jalan),
   launch TizenBrew lalu tunggu benar-benar tampil.
   Catatan: document.visibilityState di Tizen tetap "visible" walau app di background,
   jadi REST `visible` dipakai sebagai sumber kebenaran. */
static int wake_screen(int *fdp, int *portp){
    int st=page_visible_try(*fdp);
    /* catatan: field `visible` REST tidak bisa dipercaya untuk TizenBrew
       (selalu false walau app di layar), jadi hanya dipakai sebagai info debug */
    if(st==1){
        if(getenv("TVPLAY_DEBUG") && app_visible_rest()==0)
            TLOGF("[tvplay] (info) REST visible=false, visibilityState=visible\n");
        return 0;
    }
    TLOGF("[tvplay] webview hidden (minimize) -> launch TizenBrew\n");
    if(launch_tizenbrew()!=0) return -1;
    for(int i=0;i<50;i++){
        sleep_ms(160);
        st=page_visible_try(*fdp);
        if(st==1){ TLOGF("[tvplay] visible lagi (%d ms)\n", (i+1)*160); return 0; }
        if(st<0 && (i%5)==4){ if(reconnect_cdp(fdp,portp)!=0 && portp) *portp=0; }
    }
    TLOGF("[tvplay] gagal membuat webview visible\n");
    return -1;
}

/* terapkan loop; want<0 = ikut state tersimpan (/root/tv/data/loop) */
static int apply_loop(int fd, int want){
    if(want<0) want=saved_loop();
    if(want<0) return 0;
    char expr[768];
    snprintf(expr,sizeof(expr),
        "(function(){try{var want=%s;var now=want;var did=false;"
        "var g=" PLAYER_JS ";"
        "if(g&&typeof g.setLoopVideo==='function'){g.setLoopVideo(want);did=true;try{if(typeof g.getLoopVideo==='function') now=!!g.getLoopVideo();}catch(e){}}"
        "var v=document.querySelector('video');"
        "if(v){try{v.loop=want;if(!did) now=!!v.loop;did=true;}catch(e){}}"
        "if(!did) return JSON.stringify({ok:false,err:'no loop control'});"
        "return JSON.stringify({ok:true,repeat:now});}catch(e){return JSON.stringify({ok:false,err:String(e).slice(0,120)});}})()",
        want?"true":"false");
    char *r=eval_value(fd,expr,3000);
    if(!r) return -1;
    int ok = json_ok(r);
    free(r);
    return ok?0:-1;
}

static void usage(void){
    fprintf(stderr,
        "tvplay - kendali YouTube TV (CDP, tanpa UI)\n\n"
        "Pemakaian:\n"
        "  tvplay play [-r] <judul|id|url>  Cari & putar video (-r/--repeat = loop on)\n"
        "  tvplay ensure                Bangunkan webview (minimize), pulihkan video terakhir, resume, loop\n"
        "  tvplay front                 Paksa tampil ke depan (kill+launch, restore posisi) jika layar di beranda\n"
        "  tvplay watch [detik]         Pengawal: pulihkan otomatis kalau halaman reset/beranda, audio-only, loop hilang (default 5s)\n"
        "  tvplay watch stop            Hentikan pengawal\n"
        "  (-q / --quiet bisa dipakai di perintah mana pun untuk output senyap)\n"
        "  tvplay status                Status player (vid/t/dur/paused/loop/vis/rs/title), 1 roundtrip\n"
        "  tvplay next                  Video berikutnya (repeat off sementara, lalu on lagi)\n"
        "  tvplay pause                 Pause\n"
        "  tvplay resume                Resume + wake screen + loop tersimpan\n"
        "  tvplay stop                  Stop\n"
        "  tvplay on                    Nyalakan TV dari standby (idempoten)\n"
        "  tvplay off                   Matikan TV ke standby (idempoten)\n"
        "  tvplay vol [get|0-100|+N|-N] Baca/set volume TV (UPnP; +N/-N relatif)\n"
        "  tvplay mute [get|0|1|on|off] Baca/set mute TV (UPnP)\n"
        "  tvplay repeat [get|on|off|toggle]  Baca/set loop video (state disimpan untuk play/ensure)\n"
        "  tvplay seek <+/-detik|detik> Mundur/maju relatif (+/-) atau lompat ke detik absolut\n"
        "  tvplay back [detik]          Mundur N detik (default 10)\n"
        "  tvplay fwd [detik]           Maju N detik (default 10)\n\n"
        "Env:\n"
        "  TV_HOST        IP TV (auto: env > config.env > ARP > REST lintas subnet)\n"
        "  TV_CDP_PORT    Paksa port CDP (menghindari scan)\n"
        "  TV_DMR_PORT    Port UPnP DMR (default 9197)\n"
        "  TV_PAIR_WAIT   Lama tunggu pairing/Allow di TV (default 120 detik)\n"
        "  TVPLAY_PAIR=1  Paksa minta token pairing (abaikan cooldown 600 detik)\n"
        "  TVPLAY_DEBUG=1 Log CDP mentah\n"
        "  TVPLAY_QUIET=1 Bisukan log [tvplay] ke stderr (atau flag -q/--quiet)\n"
        "  TVPLAY_REPEAT  overrides 1/0 untuk loop otomatis saat play/ensure\n\n"
        "Contoh:\n"
        "  tvplay play -r cuma kamu versi reggae\n"
        "  tvplay next\n"
        "  tvplay vol 10\n");
}

static int cmd_status(int fd){
    pstate s;
    if(read_state(fd,&s)<0){
        fprintf(stderr,"error: gagal baca status\n"); return 1;
    }
    printf("vid=%s t=%.1f dur=%.1f paused=%s loop=%s vis=%s rs=%d hash=%s wt=%s muted=%s title=%s\n",
        s.vid, s.t, s.dur, (s.paused==1?"true":(s.paused==0?"false":"unknown")),
        (s.loop==1?"true":(s.loop==0?"false":"unknown")), s.vis, s.rs,
        s.hash[0]?s.hash:"?", (s.wt==1?"1":(s.wt==0?"0":"?")),
        (s.muted==1?"true":(s.muted==0?"false":"?")), s.title);
    if(strcmp(s.vis,"visible")!=0)
        TLOGF("[tvplay] webview %s (app minimize?) -> jalankan 'tvplay ensure'\n", s.vis[0]?s.vis:"unknown");
    return 0;
}

static void try_select_profile(int fd){
    const char *js = "(function(){"
        "var txt=((document.body&&document.body.innerText)||'').replace(/\\s+/g,' ');"
        "if(txt.indexOf('Tonton sebagai tamu')<0 && txt.indexOf('Tambahkan akun')<0) return '';"
        "var els=document.querySelectorAll('*');"
        "for(var i=0;i<els.length;i++){var e=els[i],t=(e.innerText||'').replace(/\\s+/g,' ').trim();"
        "if(t.length<4||t.length>70) continue;"
        "if(/Tambahkan akun|Tonton sebagai tamu/i.test(t)) continue;"
        "if(t.indexOf('@')<0) continue;"
        "var r=e.getBoundingClientRect(); if(r.width<60||r.height<20) continue;"
        "return JSON.stringify({t:t.slice(0,40),x:Math.round(r.left+r.width/2),y:Math.round(r.top+r.height/2)});} return '';})()";
    char *raw = eval_value(fd, js, 8000);
    if(!raw || !*raw || strcmp(raw,"null")==0 || strcmp(raw,"\"\"")==0){ if(raw) free(raw); return; }
    /* raw is a JSON string value containing JSON; parse inner */
    /* eval_value already unescaped one level; sometimes it returns the inner json */
    char *inner = raw;
    if(raw[0]=='"') inner = raw; /* shouldn't happen after unescape */
    const char *px=strstr(inner,"\"x\":"); const char *py=strstr(inner,"\"y\":");
    if(px && py){
        int x=atoi(px+4), y=atoi(py+4);
        if(x>0 && y>0){
            TLOGF("[tvplay] pilih profil (auto, layar pemilih muncul)\n");
            g_tap_site="profil"; cdp_tap(fd,x,y);
            sleep_ms(3000);
        }
    }
    free(raw);
}

static int picker_visible_cdp(int fd){
    char *v = eval_value(fd, "(function(){var t=((document.body&&document.body.innerText)||''); return (t.indexOf('Tonton sebagai tamu')>=0||t.indexOf('Tambahkan akun')>=0)?'1':'0';})()", 5000);
    int ok = (v && strcmp(v,"1")==0);
    if(v) free(v);
    return ok;
}

static void wait_and_select_profile(int fd, int timeout_ms){
    double deadline=now_ms()+(double)timeout_ms;
    while(now_ms()<deadline){
        if(picker_visible_cdp(fd)){
            try_select_profile(fd);
            /* tunggu picker hilang (maks 4s, tidak melewati deadline global) */
            double d2=now_ms()+4000;
            while(now_ms()<d2){ sleep_ms(300); if(!picker_visible_cdp(fd)) return; }
            return;
        }
        double rem=deadline-now_ms(); if(rem<=0) break;
        sleep_ms(rem>500?500:(int)rem);
    }
}

/* Kirim tombol BACK lewat CDP (trusted) supaya router YouTube TV benar-benar
   navigasi ke beranda, bukan cuma mengganti hash. */
static void send_back_key(int fd){
    static const char *down="{\"type\":\"rawKeyDown\",\"windowsVirtualKeyCode\":10009,"
        "\"nativeVirtualKeyCode\":10009,\"key\":\"GoBack\",\"code\":\"GoBack\"}";
    static const char *up="{\"type\":\"keyUp\",\"windowsVirtualKeyCode\":10009,"
        "\"nativeVirtualKeyCode\":10009,\"key\":\"GoBack\",\"code\":\"GoBack\"}";
    char *r=cdp_call(fd,"Input.dispatchKeyEvent",down,3000); if(r) free(r);
    r=cdp_call(fd,"Input.dispatchKeyEvent",up,3000); if(r) free(r);
}

/* Tinggalkan halaman watch (BACK sekali), tanpa mensyaratkan sampai beranda:
   route apa pun yang bukan watch bisa dipakai (beranda atau halaman pencarian
   sudah punya kotak Telusuri). BACK berulang berisiko menutup app. */
static int leave_watch(int fd){
    for(int i=0;i<2;i++){
        pstate s; memset(&s,0,sizeof(s));
        if(read_state(fd,&s)==0 && !on_watch(&s)){ sleep_ms(250); return 0; }
        send_back_key(fd);
        for(int j=0;j<12;j++){
            sleep_ms(100);
            memset(&s,0,sizeof(s));
            if(read_state(fd,&s)==0 && !on_watch(&s)){ sleep_ms(250); return 0; }
        }
    }
    return -1;
}

/* Teks pencarian asli (kalau input user berupa judul, bukan id/url).
   Dipakai jalur UI pencarian: video baru tidak perlu reload halaman. */
static const char *g_query_text = NULL;
/* id video yang benar-benar dibuka (bisa beda upload dari id yang diminta) */
static char g_last_open_vid[16] = {0};

static int cmd_play(int *fdp, int *portp, const char *query){
    int fd=*fdp;
    g_last_open_vid[0]=0;
    TLOGF("[tvplay] resolve: %s\n", query);
    char *id = resolve_query_to_id(query);
    if(!id){ fprintf(stderr,"error: tidak bisa menemukan videoId untuk query '%s'\n", query); return 2; }
    TLOGF("[tvplay] videoId: %s\n", id);
    /* Untuk input berupa id/URL, ambil judulnya supaya bisa dibuka lewat
       pencarian (jalur tanpa reload/splash). Gagal ambil judul -> cari id-nya. */
    char *title_tmp=NULL, title_q[512]={0};
    const char *stext=query;
    if(looks_like_video_id(query) || extract_video_id_from_url(query)){
        title_tmp=fetch_video_title(id);
        if(title_tmp && *title_tmp){
            title_to_query(title_tmp,title_q,sizeof(title_q));
            stext = *title_q ? title_q : title_tmp;
        } else stext = id;
        TLOGF("[tvplay] teks pencarian: %s\n", stext);
    }
    g_query_text = stext;

    /* jika cold start menampilkan pemilih profil, pilih dulu agar tidak ada double-picker */
    if(picker_visible_cdp(fd)){
        TLOGF("[tvplay] pemilih profil terdeteksi (cold start), pilih profil dulu\n");
        try_select_profile(fd);
        sleep_ms(800);
    }

    /* Bila halaman watch sedang memutar video LAIN, judul/channel/views di layar
       masih milik video itu (watch page di-render dari data route, bukan dari
       player). `loadVideoById` saja tidak memperbaruinya -> metadata tidak sinkron.
       Solusi: kembali ke beranda lalu muat ulang route watch untuk video target
       (kartu video target bila ada di beranda; kalau tidak, reload ber-hash). */
    pstate s0; memset(&s0,0,sizeof(s0));
    int pre_opened=0, from_watch=0;
    if(read_state(fd,&s0)==0 && on_watch(&s0) && strcmp(s0.vid,id)!=0){
        TLOGF("[tvplay] halaman watch memutar video lain (%s) -> keluar dulu, target dibuka lewat pencarian\n", s0.vid);
        from_watch=1;
        if(leave_watch(fd)==0){
            if(getenv("TVPLAY_DEBUG")){
                char *h=eval_value(fd,"location.hash||'-'",3000);
                TLOGF("[tvplay] keluar dari halaman watch (hash=%s)\n", h?h:"?");
                if(h) free(h);
            } else TLOGF("[tvplay] keluar dari halaman watch (tidak perlu splash)\n");
        }
    }

    /* route-first: kalau belum benar-benar di halaman watch, buka via navigasi
       (kartu preview; reload ber-hash hanya fallback). */
    memset(&s0,0,sizeof(s0));
    if(read_state(fd,&s0)==0 && !watch_visible(&s0)){
        /* posisi lama hanya dipakai kalau video yang diminta SAMA (resume);
           video berbeda harus mulai dari 0, bukan dari menit video sebelumnya */
        double p0=(!strcmp(s0.vid,id) && s0.dur>1.0 && s0.t>1.0)? s0.t : 0.0;
        if(open_watch(fd,id,p0,from_watch)==0) pre_opened=1;
    }
    /* kalau yang terbuka ternyata upload lain (id persis tidak ada di hasil
       pencarian), pakai id yang benar-benar terbuka agar verifikasi konsisten */
    if(pre_opened && g_last_open_vid[0] && strcmp(g_last_open_vid,id)!=0){
        TLOGF("[tvplay] terbuka video %s (diminta %s) -> dipakai video yang terbuka\n",
                g_last_open_vid, id);
        free(id); id=strdup(g_last_open_vid);
    }

    char expr[1024];
    snprintf(expr,sizeof(expr),
        "(function(){try{var g=" PLAYER_JS ";"
        "if(!g||typeof g.loadVideoById!=='function') return JSON.stringify({ok:false,err:'no loadVideoById'});"
        "g.loadVideoById({videoId:'%s'}); if(g.playVideo) g.playVideo(); return JSON.stringify({ok:true});"
        "}catch(e){return JSON.stringify({ok:false,err:String(e).slice(0,120)});}})()", id);
    if(!pre_opened){
        char *res = eval_value(fd, expr, 4000);
        if(!res){ fprintf(stderr,"error: gagal memanggil loadVideoById\n"); free(id); return 3; }
        TLOGF("[tvplay] call: %s\n", res);
        if(!json_ok(res)){
            fprintf(stderr,"error: loadVideoById gagal: %s\n", res);
            free(res); free(id); return 3;
        }
        free(res);
        if(try_confirm_play(fd)) sleep_ms(500);
    }

    /* cek picker singkat (cold start bisa muncul telat); tidak ada picker = tidak nunggu */
    if(picker_visible_cdp(fd)) wait_and_select_profile(fd, 1500);

    /* verifikasi adaptif: berhenti begitu yakin sudah main (bukan 5x sleep 2s) */
    pstate s; memset(&s,0,sizeof(s));
    int recovered=(pre_opened && g_last_open_reload); /* reload/relaunch -> perlu cek layer & stabilitas */
    const int waits[8]={0,180,300,450,650,850,1100,1400};
    double t1=0, prev_t=-1; int good=0; double delta=0;
    for(int i=0;i<8;i++){
        if(waits[i]) sleep_ms(waits[i]);
        if(read_state(fd,&s)<0) continue;
        if(s.paused!=0 && s.rs<=1 && try_confirm_play(fd)){ sleep_ms(500); read_state(fd,&s); }
        if(getenv("TVPLAY_DEBUG") || i==0)
            TLOGF("[tvplay] tick %d vid=%s t=%.1f dur=%.1f paused=%s rs=%d\n", i, s.vid, s.t, s.dur, (s.paused==1?"true":(s.paused==0?"false":"unknown")), s.rs);
        if(on_watch(&s) && !strcmp(s.vid,id) && dur_valid(s.dur) && s.paused==0 && (s.t>0.2 || s.rs>=2)){
            if(prev_t>=0 && s.t-prev_t>0.15){ delta=s.t-prev_t; good=1; break; }  /* sudah terbukti maju */
            prev_t=s.t; good=1;   /* kandidat: butuh 1 sampel lagi */
        }
    }
    /* kalau belum terbukti maju dari 2 sampel berurutan, konfirmasi singkat.
       Buffering awal (cold start) bisa lambat: kalau masih paused=0 & rs>=2,
       beri satu window tambahan sebelum menyatakan gagal. */
    if(!(good && delta>0.15)){
        good=0;
        t1=s.t; sleep_ms(400); read_state(fd,&s);
        delta=s.t-t1;
        if(delta>0.2 && s.paused==0 && !strcmp(s.vid,id) && dur_valid(s.dur) && on_watch(&s)){
            good=1;
        } else if(s.paused==0 && s.rs>=2 && !strcmp(s.vid,id) && dur_valid(s.dur) && on_watch(&s)){
            double tbase=s.t;
            sleep_ms(700); read_state(fd,&s);
            delta += (s.t-tbase);
            if(delta>0.2 && s.paused==0) good=1;
        }
        /* klip pendek yang di-loop: t bisa mundur saat reset ke 0, jadi bukti
           "sedang main" cukup dari route watch + readyState, bukan delta. */
        if(!good && playing_short(&s,id)) good=1;
        /* masih macet (cued / rs=0 / dur=0): recovery reload sekali */
        if(!good && (s.paused==1 || s.rs<=1 || !dur_valid(s.dur)) && strcmp(s.vis,"visible")==0){
            if(recover_reload(fd,id)==0){
                recovered=1;   /* reload -> jalankan cek layer + stabilitas di bawah */
                double prev2=-1; good=0; delta=0;
                const int w2[6]={300,400,500,650,800,1000};
                for(int i=0;i<6;i++){
                    sleep_ms(w2[i]);
                    if(read_state(fd,&s)<0) continue;
                    if(getenv("TVPLAY_DEBUG"))
                        TLOGF("[tvplay] retry tick %d t=%.1f dur=%.1f rs=%d paused=%s\n", i, s.t, s.dur, s.rs, (s.paused==1?"true":(s.paused==0?"false":"unknown")));
                    if(on_watch(&s) && !strcmp(s.vid,id) && dur_valid(s.dur) && s.paused==0 && (s.t>0.2 || s.rs>=2)){
                        if(prev2>=0 && s.t-prev2>0.15){ delta=s.t-prev2; good=1; break; }
                        prev2=s.t; good=1;
                    }
                }
                if(!(good && delta>0.15)){
                    good=0; t1=s.t; sleep_ms(500); read_state(fd,&s); delta=s.t-t1;
                    if(delta>0.15 && s.paused==0 && !strcmp(s.vid,id)) good=1;
                    if(!good && playing_short(&s,id)) good=1;
                }
            }
        }
    }

    if(!good && !watch_visible(&s)){
        /* posisi lama HANYA untuk video yang sama; video lain mulai dari 0 */
        double pos0 = (!strcmp(s.vid,id) && s.dur>1.0 && s.t>1.0)? s.t : 0.0;
        for(int attempt=0; attempt<2 && !good; attempt++){
            TLOGF("[tvplay] buka halaman watch (percobaan %d, hash=%s wt=%d)\n",
                attempt+1, s.hash[0]?s.hash:"?", s.wt);
            recovered=1;
            if(open_watch(fd,id,pos0,0)!=0) continue;
            double tb=s.t;
            for(int i=0;i<12;i++){
                sleep_ms(350);
                if(read_state(fd,&s)<0) continue;
                if(watch_visible(&s) && s.paused==0 && s.t-tb>0.15 && !strcmp(s.vid,id)){ delta=s.t-tb; good=1; break; }
                if(s.t>tb) tb=s.t;
            }
        }
        /* masih gagal: reload halaman biasa, terakhir relaunch */
        if(!good){
            if(recover_reload(fd,id)==0){
                recovered=1;
                double tb=s.t;
                for(int i=0;i<10;i++){
                    sleep_ms(400);
                    if(read_state(fd,&s)<0) continue;
                    if(watch_visible(&s) && s.paused==0 && s.t-tb>0.15 && !strcmp(s.vid,id)){ delta=s.t-tb; good=1; break; }
                    if(s.t>tb) tb=s.t;
                }
            }
        }
        if(!good){
            double posr=(!strcmp(s.vid,id) && s.dur>1.0 && s.t>1.0)? s.t : pos0;
            TLOGF("[tvplay] halaman watch tidak bisa dipakai -> relaunch (last resort)\n");
            if(recover_foreground(&fd,portp,id,posr)==0){
                recovered=1;
                double tb=s.t; sleep_ms(700); read_state(fd,&s); delta=s.t-tb;
                good=(playing_short(&s,id) && (delta>0.15 || s.dur<=60.0));
            }
        }
    }

    /* Layar hitam + audio jalan: layer video tidak terpasang (terjadi setelah
       halaman di-reload ke route watch, termasuk cold start). Perbaikan murahnya
       bukan relaunch app: panggil loadVideoById sekali lagi di posisi yang sama;
       pipeline video dibuat ulang dan gambar langsung tampil. */
    if(good && g_last_open_reload){   /* black+audio hanya terjadi setelah halaman di-reload */
        double ppos=s.t;
        int plane=plane_visible(fd,&ppos);
        /* Sinyal fps kadang menyatakan gambar tampil padahal layar hitam, jadi
           pipeline video selalu dipasang ulang sekali (murah, posisi tetap). */
        for(int i=0;i<2;i++){
            if(i>0 && plane==1) break;
            double p0=(ppos>1.0)?ppos:0.0;
            TLOGF("[tvplay] gambar belum tampil (plane=%d) -> muat ulang video di %.1f s\n", plane, p0);
            if(load_at(fd,id,p0)!=0) break;
            double tb=s.t;
            for(int k=0;k<6;k++){
                sleep_ms(400);
                if(read_state(fd,&s)<0) continue;
                if(s.t-tb>0.15) break;
            }
            delta=s.t-tb;
            good=playing_short(&s,id);
            plane=plane_visible(fd,&ppos);
        }
        if(plane==0)
            TLOGF("[tvplay] peringatan: gambar masih belum tampil setelah muat ulang\n");
    }

    int loop_rc = apply_loop(fd, OPT_LOOP);
    if(loop_rc==0 && OPT_LOOP>=0) write_small_file(LOOP_PATH, OPT_LOOP?"1":"0");
    int loop_now = (loop_rc==0) ? (OPT_LOOP>=0?OPT_LOOP:saved_loop()) : s.loop;
    write_small_file(LAST_VID_PATH,id);

    /* Video pendek sah: yang penting route watch + vid cocok + playing.
       delta>0 tetap disyaratkan untuk video panjang; klip loop bisa mundur. */
    int ok = (good && playing_short(&s,id) && (delta>0.15 || s.dur<=60.0));

    /* loop bisa ter-reset oleh restart/reload saat recovery: pastikan sekali lagi */
    if((OPT_LOOP==1 || (OPT_LOOP<0 && saved_loop()==1)) && s.loop!=1){
        apply_loop(fd, 1);
        pstate sl; memset(&sl,0,sizeof(sl));
        if(read_state(fd,&sl)==0) s=sl;
    }
    loop_now = s.loop;

    /* stabilitas: setelah recovery, webview YT kadang reload sendiri ke beranda
       (insiden 2026-12-14). Tanpa daemon: cek singkat + sekali perbaikan murah. */
    if(ok && recovered){
        sleep_ms(1200);
        pstate st2; memset(&st2,0,sizeof(st2));
        if(read_state(fd,&st2)==0 && (!watch_visible(&st2) || strcmp(st2.vid,id)!=0)){
            double pos2=(!strcmp(st2.vid,id) && st2.dur>1.0 && st2.t>1.0)?st2.t:0.0;
            TLOGF("[tvplay] pasca-recovery halaman reset (hash=%s vid=%s) -> pulihkan murah\n",
                st2.hash[0]?st2.hash:"?", st2.vid[0]?st2.vid:"-");
            if(load_at(fd,id,pos2)==0){
                double tb=st2.t; int st_ok=0;
                for(int i=0;i<8;i++){
                    sleep_ms(400);
                    if(read_state(fd,&st2)<0) continue;
                    if(watch_visible(&st2) && st2.paused==0 && st2.t-tb>0.15 && !strcmp(st2.vid,id)){
                        delta=st2.t-tb; st_ok=1; break;
                    }
                    if(st2.t>tb) tb=st2.t;
                }
                ok=st_ok;
            } else ok=0;
            s=st2;
            if((OPT_LOOP==1 || (OPT_LOOP<0 && saved_loop()==1)) && s.loop!=1){
                apply_loop(fd, 1);
                read_state(fd,&s);
            }
            loop_now=s.loop;
        }
    }

    /* selaraskan URL dengan video yang benar-benar diputar: saat video diganti
       lewat API di halaman watch, router YouTube TV tetap menunjuk video lama
       (atau video berikutnya), sehingga status/hash jadi menyesatkan. */
    if(ok && !strcmp(s.vid,id)){
        char sexpr[512];
        snprintf(sexpr,sizeof(sexpr),
            "(function(){try{if((location.hash||'').indexOf('v=%s')>=0)return 'same';"
            "history.replaceState(null,'','#/watch?v=%s&list=RD%s');return 'synced';}"
            "catch(e){return String(e);}})()", id, id, id);
        char *sr=eval_value(fd,sexpr,1500);
        if(sr){ if(getenv("TVPLAY_DEBUG")) TLOGF("[tvplay] hash sync: %s\n",sr); free(sr); }
    }

    /* berhenti otomatis kalau pengguna kembali ke beranda */
    if(on_watch(&s)) install_back_guard(fd);

    /* simpan posisi terakhir (dipakai ensure/front/play berikutnya) */
    if(s.t>0.5){ char pb[32]; snprintf(pb,sizeof(pb),"%.1f",s.t); write_small_file(LAST_POS_PATH,pb); }

    printf("OK=%s vid=%s t=%.1f dur=%.1f paused=%s delta=%.1f loop=%s title=%s\n",
        ok?"true":"false", s.vid, s.t, s.dur, (s.paused==1?"true":(s.paused==0?"false":"unknown")), delta,
        (loop_now==1?"true":(loop_now==0?"false":"unknown")), s.title);

    int ret = ok?0:4;
    if(!ok){
        /* cache yang menyesatkan dibuang supaya percobaan berikutnya mencari
           ulang. Aturan "putar hasil teratas" tidak diubah. */
        if(g_cache_used_for[0]){
            if(getenv("TVPLAY_DEBUG")) TLOGF("[tvplay] play gagal -> buang cache '%s'\n", g_cache_used_for);
            cache_drop_query(g_cache_used_for);
        }
        if(!g_quiet){
            if(strcmp(s.vid,id)!=0) fprintf(stderr,"warn: vid mismatch (got %s expected %s)\n", s.vid, id);
            if(!dur_valid(s.dur)) fprintf(stderr,"warn: durasi belum terbaca (dur=%.1f)\n", s.dur);
            if(delta<=0.3) fprintf(stderr,"warn: posisi tidak maju (delta=%.1f) — cek 'tvplay status' / 'tvplay ensure'\n", delta);
            if(s.paused!=0) fprintf(stderr,"warn: paused=%d\n", s.paused);
            if(!on_watch(&s)) fprintf(stderr,"warn: bukan halaman watch (hash=%s)\n", s.hash[0]?s.hash:"?");
        }
    }
    *fdp=fd;
    free(id);
    return ret;
}

/* dialog YouTube TV: "Anda ingin memutar video ini? ... Ya, putar"
   muncul saat loadVideoById dari luar tanpa gesture (cold start) */
static int try_confirm_play(int fd){
    const char *js =
        "(function(){var b=(document.body&&document.body.innerText)||'';"
        "if(b.indexOf('Anda ingin memutar video ini')<0 && b.indexOf('diminta dari luar aplikasi')<0) return '';"
        "var all=document.querySelectorAll('*');"
        "for(var i=0;i<all.length;i++){var e=all[i],t=(e.innerText||'').trim();"
        "if(t.length<3||t.length>20) continue;"
        "if(t.indexOf('putar')<0) continue;"
        "var r=e.getBoundingClientRect(); if(r.width<40||r.height<15) continue;"
        "return JSON.stringify({x:Math.round(r.left+r.width/2),y:Math.round(r.top+r.height/2),t:t});}return '';})()";
    char *v=eval_value(fd,js,3000);
    if(!v || !*v){ if(v) free(v); return 0; }
    const char *px=strstr(v,"\"x\":"); const char *py=strstr(v,"\"y\":");
    int x=px?atoi(px+4):0, y=py?atoi(py+4):0;
    if(x>0 && y>0){
        TLOGF("[tvplay] dialog konfirmasi terdeteksi -> klik 'putar' (%d,%d)\n", x, y);
        g_tap_site="dialog-putar"; cdp_tap(fd,x,y);
        free(v);
        return 1;
    }
    free(v);
    return 0;
}

/* recovery reload dinonaktifkan (sesuai permintaan): jangan reload halaman agar tidak ada splash */
static int recover_reload(int fd, const char *id){
    (void)fd; (void)id;
    TLOGF("[tvplay] fallback reload dinonaktifkan (skip hard reload)\n");
    return -1;
}

/* paksa app tampil ke depan: kill + launch ulang (satu-satunya cara yang bekerja
   saat app "audio-only" di background), lalu load video lagi dari posisi terakhir. */
static int recover_foreground(int *fdp, int *portp, const char *id, double pos){
    TLOGF("[tvplay] pemutar tidak sehat -> restart app ke depan (last resort)\n");
    char *tok=read_token();
    if(!tok) return -1;
    char auth[1200]; snprintf(auth,sizeof(auth),"Bearer %s", tok); free(tok);
    char path[256]; snprintf(path,sizeof(path),"/api/v2/applications/%s", APP_ID);
    int d=http_delete(TV_HOST,8001,path,auth);
    TLOGF("[tvplay] app ditutup (rc=%d)\n", d);
    double tstop=now_ms()+6000;
    while(now_ms()<tstop){ sleep_ms(150); if(app_running_rest()==0) break; }
    if(*fdp>=0){ close(*fdp); *fdp=-1; }
    sleep_ms(300);
    if(launch_tizenbrew()!=0) return -1;

    /* deadline global + backoff: cold start boleh lambat, tapi tidak boleh
       menggantung tanpa batas (dulu 160x250ms + retry di dalamnya). */
    int got=0, backoff=250;
    double deadline=now_ms()+40000;
    while(now_ms()<deadline){
        sleep_ms(backoff);
        int p=get_port(); if(p<=0) continue;
        char *ws=find_ws_url(p); if(!ws) continue;
        int nfd=ws_connect_url(ws); free(ws); if(nfd<0) continue;
        *fdp=nfd; if(portp) *portp=p;
        if(ensure_youtube_page(fdp)==0){ got=1; break; }
        if(*fdp>=0) close(*fdp);
        *fdp=-1;
        backoff = backoff<1000 ? backoff*2 : 1000;
    }
    if(!got){ TLOGF("[tvplay] gagal menyiapkan halaman setelah restart\n"); return -1; }
    wait_for_player_api(*fdp, 8000);
    g_last_open_reload=1;   /* cold start: risiko layar hitam+audio perlu cek layer */

    char suffix[48]; suffix[0]=0;
    if(pos>1.0) snprintf(suffix,sizeof(suffix),",startSeconds:%.1f", pos);
    char expr[768];
    snprintf(expr,sizeof(expr),
        "(function(){try{var g=" PLAYER_JS ";if(!g||!g.loadVideoById) return JSON.stringify({ok:false,err:'no player'});"
        "g.loadVideoById({videoId:'%s'%s}); if(g.playVideo) g.playVideo(); return JSON.stringify({ok:true});"
        "}catch(e){return JSON.stringify({ok:false,err:String(e).slice(0,120)});}})()", id, suffix);
    char *lr=eval_value(*fdp,expr,4000);
    if(!lr) return -1;
    int lrc=json_ok(lr);
    TLOGF("[tvplay] load(%s,pos=%.1f): %s\n", id, pos, lr);
    free(lr);
    if(!lrc) return -1;
    if(try_confirm_play(*fdp)) sleep_ms(500);

    /* profil bisa muncul terlambat setelah load (cold start): pilih lalu muat ulang */
    int settled=0;
    for(int i=0;i<14;i++){
        sleep_ms(350);
        if(picker_visible_cdp(*fdp)){
            TLOGF("[tvplay] pemilih profil muncul, pilih profil\n");
            try_select_profile(*fdp);
            sleep_ms(900);
            char *r2=eval_value(*fdp,expr,4000); if(r2) free(r2);
            if(try_confirm_play(*fdp)) sleep_ms(500);
            continue;
        }
        pstate chk; memset(&chk,0,sizeof(chk));
        if(read_state(*fdp,&chk)==0){
            if(chk.vid[0] && chk.dur>1.0 && (chk.t>0.2 || chk.rs>=2)){ settled=1; break; }
            if((i%4)==3){
                char *r3=eval_value(*fdp,expr,4000); if(r3) free(r3);
                if(try_confirm_play(*fdp)) sleep_ms(500);
            }
        }
    }
    if(!settled) TLOGF("[tvplay] peringatan: video belum terkonfirmasi setelah restore\n");
    apply_loop(*fdp, OPT_LOOP);
    TLOGF("[tvplay] app di depan, video dipulihkan (%s)\n", id);
    return 0;
}

/* ensure: bangunkan webview kalau minimize, pastikan halaman YouTube + video tetap main + loop */
static int cmd_ensure(int *fdp){
    int fd=*fdp;
    int port = get_port();
    if(wake_screen(&fd,&port)!=0) return 1;
    if(ensure_youtube_page(&fd)!=0) return 1;
    wait_for_player_api(fd, 4000);

    pstate s; memset(&s,0,sizeof(s));
    if(read_state(fd,&s)<0){ fprintf(stderr,"error: gagal baca status\n"); return 1; }
    if(s.paused!=0 && s.rs<=1 && try_confirm_play(fd)){ sleep_ms(500); read_state(fd,&s); }

    int loaded=0;
    if(!s.vid || s.dur<1.0 || s.rs<=0){
        char last[64]={0};
        if(read_small_file(LAST_VID_PATH,last,sizeof(last)) && looks_like_video_id(last)){
            char expr[768];
            snprintf(expr,sizeof(expr),
                "(function(){try{var g=" PLAYER_JS ";if(!g||!g.loadVideoById) return JSON.stringify({ok:false,err:'no player'});"
                "g.loadVideoById({videoId:'%s'}); return JSON.stringify({ok:true});}catch(e){return JSON.stringify({ok:false,err:String(e).slice(0,120)});}})()", last);
            char *r=eval_value(fd,expr,4000);
            if(r){
                loaded = json_ok(r);
                if(getenv("TVPLAY_DEBUG")) TLOGF("[tvplay] restore last vid %s: %s\n", last, r);
                free(r);
            }
            if(loaded){
                TLOGF("[tvplay] restore video terakhir: %s\n", last);
                for(int i=0;i<8;i++){
                    sleep_ms(200);
                    read_state(fd,&s);
                    if(s.paused==0 && s.t>0.2) break;
                }
            }
        }
    }

    if(s.paused==1 || s.paused<0){
        char *r=eval_value(fd,"(function(){try{var g=" PLAYER_JS ";if(g&&g.playVideo) g.playVideo(); return 'ok';}catch(e){return String(e);}})()",3000);
        if(r) free(r);
    }
    apply_loop(fd, OPT_LOOP);

    double t1=s.t; sleep_ms(400);
    read_state(fd,&s);
    double delta=s.t-t1;
    /* cold start / bangun dari minimize: player bisa butuh beberapa ratus ms
       sebelum posisi mulai maju. Tunggu ekstra sebelum menyatakan OK=false. */
    if(delta<=0.3 && s.paused==0 && s.dur>1.0 && on_watch(&s)){
        for(int i=0; i<6 && delta<=0.3; i++){
            sleep_ms(400);
            if(read_state(fd,&s)<0) continue;
            delta=s.t-t1;
        }
    }

    /* layar hitam + audio: muat ulang video di posisi yang sama, jangan relaunch */
    if(delta>0.15 && s.vid[0]){
        double ppos=s.t;
        int plane=plane_visible(fd,&ppos);
        for(int i=0;i<2 && (plane==0 || plane==-2);i++){
            double p0=(ppos>1.0)?ppos:0.0;
            TLOGF("[tvplay] gambar belum tampil (plane=%d) -> muat ulang video di %.1f s\n", plane, p0);
            if(load_at(fd,s.vid,p0)!=0) break;
            double tb=s.t;
            for(int k=0;k<6;k++){
                sleep_ms(400);
                if(read_state(fd,&s)<0) continue;
                if(s.t-tb>0.15) break;
            }
            delta=s.t-tb;
            plane=plane_visible(fd,&ppos);
        }
    }

    if((OPT_LOOP==1 || (OPT_LOOP<0 && saved_loop()==1)) && s.loop!=1){
        apply_loop(fd, 1); read_state(fd,&s);
    }
    if(on_watch(&s)) install_back_guard(fd);

    /* satu keputusan untuk output DAN exit code (jangan OK=true tapi rc=4) */
    int ok = (delta>0.3 && s.paused==0 && s.dur>1.0 && on_watch(&s) && s.muted!=1);
    printf("OK=%s vis=%s vid=%s t=%.1f dur=%.1f paused=%s loop=%s\n",
        ok?"true":"false", s.vis, s.vid, s.t, s.dur,
        (s.paused==1?"true":(s.paused==0?"false":"unknown")),
        (s.loop==1?"true":(s.loop==0?"false":"unknown")));
    *fdp=fd;
    if(!ok){
        if(delta<=0.3) TLOGF("[tvplay] posisi tidak maju (delta=%.1f)\n", delta);
        if(!on_watch(&s)) TLOGF("[tvplay] belum di halaman watch (hash=%s)\n", s.hash[0]?s.hash:"?");
        if(s.paused!=0) TLOGF("[tvplay] paused=%d\n", s.paused);
    }
    return ok?0:4;
}

/* paksa tampil ke depan: kill + launch ulang + restore posisi (manual) */
static int cmd_front(int *fdp, int *portp){
    pstate s; memset(&s,0,sizeof(s));
    if(read_state(*fdp,&s)<0){ fprintf(stderr,"error: gagal baca status\n"); return 1; }
    char id[64]={0};
    if(s.vid[0]) strncpy(id,s.vid,sizeof(id)-1);
    else read_small_file(LAST_VID_PATH,id,sizeof(id));
    if(!looks_like_video_id(id)){ fprintf(stderr,"error: tidak ada video terakhir\n"); return 1; }
    double pos = (!strcmp(s.vid,id) && s.t>1.0? s.t : saved_pos());
    if(recover_foreground(fdp,portp,id,pos)!=0) return 1;
    /* verifikasi nyata: route watch + video yang diminta + tidak paused + t maju.
       Tanpa ini dulu OK=true walau layar masih beranda/audio-only. */
    double tbase=s.t; int good=0;
    for(int i=0;i<10;i++){
        sleep_ms(300);
        if(read_state(*fdp,&s)<0) continue;
        if(on_watch(&s) && !strcmp(s.vid,id) && s.paused==0 && dur_valid(s.dur) && s.muted!=1 &&
           (s.t-tbase>0.15 || (s.dur<=60.0 && s.rs>=2))){
            good=1; break;
        }
    }
    if(good && on_watch(&s)) install_back_guard(*fdp);
    printf("OK=%s vid=%s t=%.1f dur=%.1f paused=%s loop=%s hash=%s\n",
        good?"true":"false", s.vid, s.t, s.dur,
        (s.paused==1?"true":(s.paused==0?"false":"unknown")),
        (s.loop==1?"true":(s.loop==0?"false":"unknown")), s.hash[0]?s.hash:"?");
    return good?0:4;
}

/* muat video (opsional dari detik tertentu) lalu play */
static int load_at(int fd, const char *id, double pos){
    char suffix[64]; suffix[0]=0;
    if(pos>1.0) snprintf(suffix,sizeof(suffix),",startSeconds:%.1f", pos);
    char expr[768];
    snprintf(expr,sizeof(expr),
        "(function(){try{var g=" PLAYER_JS ";if(!g||!g.loadVideoById) return JSON.stringify({ok:false,err:'no player'});"
        "g.loadVideoById({videoId:'%s'%s}); if(g.playVideo) g.playVideo(); return JSON.stringify({ok:true});"
        "}catch(e){return JSON.stringify({ok:false,err:String(e).slice(0,120)});}})()", id, suffix);
    char *r=eval_value(fd,expr,4000);
    if(!r) return -1;
    int ok=json_ok(r);
    free(r);
    if(!ok) return -1;

    /* pastikan benar-benar di halaman watch, bukan beranda + preview thumbnail */
    char *h=eval_value(fd,"location.hash||''",3000);
    int okw=(h && strstr(h,"watch")!=NULL);
    if(h) free(h);
    if(!okw){
        if(getenv("TVPLAY_DEBUG"))
            TLOGF("[tvplay] load_at: bukan halaman watch setelah load, butuh recovery (hash bukan watch)\n");
        return -1;
    }
    return 0;
}

/* YouTube TV mengabaikan perubahan location.hash dari UI beranda (langsung revert
   ke #/), dan loadVideoById saat UI di beranda hanya memutar audio tanpa video.
   Jalan murah yang terbukti: reload dokumen dengan URL #/watch?v=<id> (app
   TizenBrew TIDAK di-restart), lalu panggil loadVideoById. */

/* Cari tile yang thumbnail-nya memuat videoId target; hanya tile yang benar-benar
   berada di dalam layar (hindari klik koordinat di luar 1920x1080). */
static int find_target_tile(int fd, const char *id, int tries, int delay_ms, int *xp, int *yp){
    int x=0,y=0;
    for(int i=0;i<tries && !(x>0 && y>0);i++){
        if(i) sleep_ms(delay_ms);
        char cexpr[1700];
        snprintf(cexpr,sizeof(cexpr),
            "(function(){var id='%s';var all=document.getElementsByTagName('*');var best=null;"
            "for(var i=0;i<all.length;i++){var e=all[i],hay='';"
            "if(e.tagName==='IMG'){hay=e.getAttribute('src')||'';}"
            "else{var st=e.getAttribute&&e.getAttribute('style');if(st)hay=st;}"
            "if(hay.indexOf(id)<0)continue;"
            "var p=e;for(var d=0;d<6&&p;d++,p=p.parentElement){var r=p.getBoundingClientRect();"
            "if(r.width>=320&&r.height>=180&&r.width<=1200&&r.height<=800"
            "&&r.top>-20&&r.top<1050&&r.left>-20&&r.left+r.width<=1940){"
            "var a=r.width*r.height;"
            "if(!best||a<best.a)best={x:Math.round(r.left+r.width/2),y:Math.round(r.top+r.height/2)};"
            "break;}}}"
            "return best?JSON.stringify(best):'';})()", id);
        char *c=eval_value(fd,cexpr,1500);
        if(c){
            const char *px=strstr(c,"\"x\":"); const char *py=strstr(c,"\"y\":");
            if(px) x=atoi(px+4);
            if(py) y=atoi(py+4);
            free(c);
        }
    }
    if(x<=0||y<=0) return -1;
    *xp=x; *yp=y; return 0;
}

/* Buka halaman watch TANPA reload halaman: klik tile di layar (beranda/hasil
   pencarian) yang thumbnail-nya memuat videoId target -> aplikasi melakukan
   navigasi internal ke halaman watch. Tanpa splash, layer video langsung
   terpasang (tidak ada layar hitam). */
static int open_watch_native(int fd, const char *id, double pos, int quick){
    (void)pos;
    int x=0,y=0;
    /* quick: beranda sudah ter-render (baru kembali dari halaman watch) -> tile
       sudah ada sejak awal, tidak perlu menunggu feed lambat (cold start). */
    if(find_target_tile(fd,id,quick?3:4,quick?150:150,&x,&y)!=0) return -2;

    TLOGF("[tvplay] klik kartu video target (%d,%d) -> navigasi watch tanpa reload\n", x, y);
    g_tap_site="kartu"; cdp_tap(fd,x,y);
    for(int i=0;i<12;i++){
        sleep_ms(200);
        pstate s; memset(&s,0,sizeof(s));
        if(read_state(fd,&s)==0 && watch_visible(&s) && !strcmp(s.vid,id)){
            snprintf(g_last_open_vid,sizeof(g_last_open_vid),"%s",id);
            return 0;
        }
    }
    return -3;
}

/* ---- jalur UI pencarian (tanpa reload halaman) ----
   Halaman hasil TIDAK me-refresh kalau hanya hash yang diubah (instance halaman
   di-cache), jadi pencarian harus benar-benar diketik lalu TELUSURI.
   Pengetikan lewat event keyboard TIDAK andal (karakter acak hilang karena
   autosuggest), jadi dipakai keyboard virtual di layar (ketuk tombol huruf). */
/* ambil peta tombol keyboard virtual: baris "LABEL X Y" */
static int kb_fetch(int fd, char *buf, size_t cap){
    char *r=eval_value(fd,
        "(function(){var els=document.getElementsByTagName('*'),o='';"
        "for(var i=0;i<els.length;i++){var e=els[i];var tn=e.tagName.toLowerCase();"
        "if(tn.indexOf('keyboard-key')<0)continue;var b=e.getBoundingClientRect();"
        "if(b.width<=0||b.height<=0)continue;"
        "var t=(e.innerText||'').replace(/\\s+/g,' ').trim();if(!t)continue;"
        "var cx=Math.round(b.left+b.width/2),cy=Math.round(b.top+b.height/2);"
        "var h=document.elementFromPoint(cx,cy);"
        "if(!h||!(h===e||e.contains(h)||(h.contains&&h.contains(e))))continue;"
        "o+=t+' '+cx+' '+cy+'\\n';}"
        "return o;})()",3000);
    if(!r) return -1;
    strncpy(buf,r,cap-1); buf[cap-1]=0; free(r);
    return 0;
}

static int kb_lookup(const char *map, const char *label, int ci, int *x, int *y){
    const char *p=map;
    while(p && *p){
        const char *sp=strchr(p,' ');
        if(sp){
            size_t n=(size_t)(sp-p);
            if(n==strlen(label) && (ci?strncasecmp(p,label,n):strncmp(p,label,n))==0){
                int a=0,b=0;
                if(sscanf(sp+1,"%d %d",&a,&b)==2 && a>0 && b>0){ if(x)*x=a; if(y)*y=b; return 0; }
            }
        }
        const char *nl=strchr(p,'\n'); p=nl?nl+1:NULL;
    }
    return -1;
}

static int kb_has(const char *map, const char *label){
    int x=0,y=0; return kb_lookup(map,label,0,&x,&y)==0;
}

/* teks di kotak pencarian ("" kalau kosong/placeholder); NULL kalau kotak tidak ada */
static char *searchbox_text(int fd){
    char *r=eval_value(fd,
        "(function(){var e=document.querySelector('ytlr-search-text-box');if(!e)return 'NOBOX';"
        "var t=(e.innerText||e.textContent||'').replace(/\\s+/g,' ').trim();"
        "if(t==='Penelusuran'||t==='Search')t='';return t;})()",1500);
    if(!r) return NULL;
    if(!strcmp(r,"NOBOX")){ free(r); return NULL; }
    return r;
}

/* teks yang diharapkan muncul di kotak setelah query diketik via keyboard layar.
   Pakai normalisasi yang sama dengan title_to_query: byte UTF-8 dipertahankan,
   aksara Latin-1 difold ke ASCII. */
static void expect_text(const char *q, char *out, size_t cap){
    size_t j=0;
    for(const char *p=q;*p && j+1<cap;){
        char f[8]; int used=fold_char(p,f,sizeof(f));
        if(used<=0) break;
        for(int k=0;k<used && j+1<cap;k++){
            unsigned char c=(unsigned char)f[k];
            if(c>=0x80 || isalnum(c)) out[j++]=f[k];
            else if(c==' ') out[j++]=' ';
        }
        p+=used;
    }
    out[j]=0;
    char *b=out, *e=out+j;
    while(b<e && *b==' ') b++;
    while(e>b && e[-1]==' ') e--;
    memmove(out,b,(size_t)(e-b)); out[e-b]=0;
}

static int kb_tap_mode(int fd, char *map, const char *label, int fast){
    int x=0,y=0;
    if(kb_lookup(map,label,0,&x,&y)!=0) return -1;
    g_tap_site=label;
    if(fast) cdp_tap_fast(fd,x,y); else cdp_tap(fd,x,y);
    return 0;
}
static int kb_clear(int fd, char *map, size_t cap){
    /* Tombol HAPUS di keyboard layar mengosongkan SELURUH teks dalam satu
       ketukan (sudah diverifikasi). Jangan pernah mengetuk HAPUS berkali-kali
       tanpa cek: dulu 25 ketukan buta mendarat di thumbnail hasil video lain. */
    for(int i=0;i<3;i++){
        char *cur=searchbox_text(fd);
        int n=cur?(int)strlen(cur):0;
        free(cur);
        if(n<=0) return 0;
        if(kb_fetch(fd,map,cap)!=0 || !kb_has(map,"HAPUS")) return -1;
        if(kb_tap_mode(fd,map,"HAPUS",0)!=0) return -1;
        sleep_ms(260);
        char *now=searchbox_text(fd);
        int m=now?(int)strlen(now):0;
        free(now);
        if(m<=0) return 0;
        if(m>=n){
            if(getenv("TVPLAY_DEBUG"))
                TLOGF("[tvplay] HAPUS tidak mengurangi teks (%d->%d) -> berhenti\n", n, m);
            return -1;
        }
    }
    char *cur=searchbox_text(fd);
    int n=cur?(int)strlen(cur):0;
    free(cur);
    return n==0?0:-1;
}

/* ketik satu karakter via event keyboard (dipakai untuk angka: layout papan
   huruf tidak memuat angka, dan berpindah layout membuat peta tombol basi) */
static void key_char(int fd, char c){
    char p[320], ks[2]={c,0};
    snprintf(p,sizeof(p),
        "{\"type\":\"keyDown\",\"windowsVirtualKeyCode\":%d,\"nativeVirtualKeyCode\":%d,"
        "\"key\":\"%s\",\"code\":\"%s\",\"text\":\"%s\",\"unmodifiedText\":\"%s\"}",
        (int)(unsigned char)c,(int)(unsigned char)c,ks,ks,ks,ks);
    char *r=cdp_call(fd,"Input.dispatchKeyEvent",p,2500); if(r) free(r);
    snprintf(p,sizeof(p),
        "{\"type\":\"keyUp\",\"windowsVirtualKeyCode\":%d,\"nativeVirtualKeyCode\":%d,"
        "\"key\":\"%s\",\"code\":\"%s\"}",
        (int)(unsigned char)c,(int)(unsigned char)c,ks,ks);
    r=cdp_call(fd,"Input.dispatchKeyEvent",p,2500); if(r) free(r);
}

/* ketik query lewat tombol keyboard layar; sambil mengetik, cek apakah tile
   target sudah muncul di panel saran/hasil (kalau ya, langsung klik).
   return 0 = tile sudah diklik (caller tinggal menunggu halaman watch),
          1 = selesai mengetik tapi tile belum muncul, -1 = gagal. */

/* Klik entri "Telusuri/Search" di panduan kiri. Aman dari halaman mana pun
   (beranda, #/browse Koleksi/Langganan, dll) — tidak perlu BACK beruntun yang
   bisa keluar app, dan tidak perlu reload. */
static int click_guide_search(int fd){
    char *r=eval_value(fd,
        "(function(){var best=null,all=document.querySelectorAll('*');"
        "for(var i=0;i<all.length;i++){var e=all[i];"
        "var t=(e.innerText||'').replace(/\\s+/g,' ').trim().toLowerCase();"
        "if(t!=='telusuri'&&t!=='search')continue;"
        "var tag=(e.tagName||'').toUpperCase();"
        "if(tag!=='YTLR-GUIDE-ENTRY-RENDERER'&&tag!=='YTLR-BUTTON'&&tag!=='YTLR-AVATAR-LOCKUP'&&tag!=='DIV')continue;"
        "var b=e.getBoundingClientRect(); if(b.width<80||b.height<30)continue;"
        "var cx=Math.round(b.left+b.width/2),cy=Math.round(b.top+b.height/2);"
        "var score=(tag==='YTLR-GUIDE-ENTRY-RENDERER'?4:tag==='YTLR-BUTTON'?3:tag==='YTLR-AVATAR-LOCKUP'?2:1);"
        "if(!best||score>best.s) best={x:cx,y:cy,s:score};}"
        "return best?JSON.stringify({x:best.x,y:best.y}):''; })()",2500);
    if(!r) return -1;
    const char *px=strstr(r,"\"x\":"); const char *py=strstr(r,"\"y\":");
    int x=0,y=0; if(px&&py){ x=atoi(px+4); y=atoi(py+4); }
    free(r);
    if(x<=0||y<=0) return -1;
    TLOGF("[tvplay] buka pencarian via panduan Telusuri (%d,%d)\n", x,y);
    g_tap_site="guide-telusuri"; cdp_tap(fd,x,y);
    return 0;
}
static int ensure_home(int fd);
/* Pastikan kotak telusur terbuka & papan tombol layar tampil. Bekerja dari
   route mana pun (beranda, #/browse Koleksi/Langganan, #/search?) tanpa BACK
   berbahaya dan tanpa reload. */
static int ensure_search_open(int fd){
    char probe[6144];
    pstate st; memset(&st,0,sizeof(st)); read_state(fd,&st);

    /* sudah di halaman pencarian dan papan tombol tampil? */
    if(kb_fetch(fd,probe,sizeof(probe))==0 && kb_has(probe,"TELUSURI"))
        return 0;

    /* route apa pun: klik entri "Telusuri" di panduan kiri. Ini membuka
       halaman pencarian + papan tombol dari Koleksi/Beranda/Langganan, tanpa
       BACK (BACK di luar watch/search bisa menutup app). */
    if(click_guide_search(fd)==0){
        for(int i=0;i<10;i++){
            sleep_ms(220);
            if(kb_fetch(fd,probe,sizeof(probe))==0 && kb_has(probe,"TELUSURI")) return 0;
        }
    }

    /* Fallback: dari beranda, tap area ikon/lencana "Telusuri". */
    memset(&st,0,sizeof(st)); read_state(fd,&st);
    if(strcmp(st.hash,"#/")==0){
        static const int pts[][2]={{516,102},{240,194},{170,102},{360,102},{516,160}};
        int n=(int)(sizeof(pts)/sizeof(pts[0]));
        for(int pass=0; pass<2; pass++){
            for(int i=0;i<n;i++){
                int tx=pts[i][0], ty=pts[i][1];
                TLOGF("[tvplay] buka kotak telusur: tap (%d,%d) hash=%s attempt=%d\n",
                        tx,ty,st.hash[0]?st.hash:"#/?", pass*n+i+1);
                g_tap_site="buka-kotak"; cdp_tap(fd,tx,ty);
                for(int w=0; w<8; w++){
                    sleep_ms(220);
                    if(kb_fetch(fd,probe,sizeof(probe))==0 && kb_has(probe,"TELUSURI")) return 0;
                }
            }
        }
    }

    /* Fallback terakhir: pastikan di beranda dulu lalu coba lagi. */
    if(ensure_home(fd)==0){
        if(click_guide_search(fd)==0){
            for(int i=0;i<10;i++){ sleep_ms(220); if(kb_fetch(fd,probe,sizeof(probe))==0 && kb_has(probe,"TELUSURI")) return 0; }
        }
    }
    if(getenv("TVPLAY_DEBUG"))
        TLOGF("[tvplay] kotak telusur tidak membuka papan tombol\n");
    return -1;
}

/* cek kotak: toleran terhadap autocomplete (kotak bisa berisi awalan kita +
   suffix saran) dan terhadap kotak yang sesaat kehilangan 1-2 aksara. */
static int kb_prefix_ok(int fd, const char *want, int k){
    char tmp[512];
    int n = k<(int)sizeof(tmp)-1 ? k : (int)sizeof(tmp)-1;
    memcpy(tmp,want,(size_t)n); tmp[n]=0;
    while(n>0 && tmp[n-1]==' ') tmp[--n]=0;
    char *got=searchbox_text(fd);
    if(!got) return 0;
    int gl=(int)strlen(got), wl=(int)strlen(tmp);
    /* Huruf yang diketik harus persis menjadi AWALAN kotak. Kalau kotak lebih
       pendek, ada aksara yang hilang -> jangan dinyatakan berhasil (dulu
       toleran -2 huruf sehingga typing dobel/hilang lolos verifikasi). */
    int ok = (gl>=wl && strncmp(got,tmp,(size_t)wl)==0 && gl<=wl+64);
    free(got);
    return ok;
}

/* Beberapa percobaan singkat: event klik & render kotak telusur tidak instan.
   Kalau langsung dinyatakan gagal, tap ulang membuat huruf dobel. */
static int kb_wait_prefix(int fd, const char *want, int k){
    for(int q=0;q<5;q++){
        sleep_ms(q==0?70:70);
        if(kb_prefix_ok(fd,want,k)) return 1;
    }
    return 0;
}

static int kb_type_scan(int fd, const char *q, const char *id, int delay_ms){
    (void)id;
    if(getenv("TVPLAY_DEBUG")) TLOGF("[tvplay] kb_type_scan mulai: %s\n", q);
    char map[6144], want[512];
    expect_text(q,want,sizeof(want));
    int wl=(int)strlen(want);
    int dbg=getenv("TVPLAY_DEBUG")!=NULL;
    double t0=dbg?now_ms():0.0;
    /* papan tombol harus benar-benar terlihat (kb_fetch hanya memuat tombol
       yang lolos hit-test) */
    int got_map=0;
    for(int i=0;i<6 && !got_map;i++){
        if(i) sleep_ms(200);
        if(kb_fetch(fd,map,sizeof(map))==0 && kb_has(map,"TELUSURI")) got_map=1;
    }
    if(!got_map){
        if(dbg) TLOGF("[tvplay] pencarian: papan tombol tidak terlihat (timeout)\n");
        return -1;
    }
    if(kb_clear(fd,map,sizeof(map))!=0){
        if(dbg) TLOGF("[tvplay] pencarian: kotak telusur tidak bisa dikosongkan\n");
        return -1;
    }
    int k=0;
    int have_map=1;   /* layout tombol stabil selama mengetik; refresh hanya bila tap gagal */
    for(const char *p=q; *p && k<wl; p++){
        unsigned char c=(unsigned char)*p;
        char label[16]={0};
        int digit=0;
        if(c==' ') snprintf(label,sizeof(label),"SPASI");
        else if(isalpha(c)) label[0]=(char)toupper(c);
        else if(isdigit(c)) digit=1;
        else continue;
        int done=0;
        for(int attempt=0; attempt<4 && !done; attempt++){
            if(digit){
                /* angka tidak ada di layout huruf: pakai event keyboard, lalu
                   verifikasi (event bisa hilang) */
                key_char(fd,(char)c);
                sleep_ms(220);
            }else{
                if(!have_map || kb_lookup(map,label,0,NULL,NULL)!=0){
                    if(kb_fetch(fd,map,sizeof(map))!=0 || !kb_has(map,"TELUSURI")){
                        if(ensure_search_open(fd)!=0) return -1;
                        if(kb_fetch(fd,map,sizeof(map))!=0) return -1;
                    }
                    have_map=1;
                }
                if(attempt==0){
                    int kx=0,ky=0;
                    if(kb_lookup(map,label,0,&kx,&ky)!=0){ have_map=0; continue; }
                    g_tap_site=label;
                    cdp_tap_send(fd,kx,ky);
                    sleep_ms(delay_ms);
                    done = kb_wait_prefix(fd,want,k+1);
                    if(!done) have_map=0;
                    continue;
                }
                if(kb_tap_mode(fd,map,label,0)!=0){
                    have_map=0;
                    if(ensure_search_open(fd)!=0) return -1;
                    continue;
                }
                sleep_ms(60);
                done = kb_wait_prefix(fd,want,k+1);
                if(done) continue;
                sleep_ms(120);
                continue;
            }
            done = kb_wait_prefix(fd,want,k+1);
            /* tap tidak masuk / panel saran menggeser tombol -> peta diambil ulang */
            if(!done && !digit) have_map=0;
        }
        if(!done){
            char *got=searchbox_text(fd);
            TLOGF("[tvplay] pencarian: ketukan '%s' tidak masuk (kotak '%s')\n",
                    digit?"(angka)":label, got?got:"(null)");
            free(got);
            return -1;
        }
        k++;
    }
    if(dbg){
        char *got=searchbox_text(fd);
        TLOGF("[tvplay] pencarian: selesai ketik %.2fs (kotak '%s', %d ketuk, jeda %d ms)\n",
                (now_ms()-t0)/1000.0, got?got:"(null)", k, delay_ms);
        free(got);
    }
    return 1;
}

/* Jalankan pencarian setelah teks diketik: ketuk baris saran yang teksnya persis
   query (YouTube TV menjalankan pencarian saat saran dipilih). Kalau tidak ada,
   pakai tombol TELUSURI di papan tombol. */
static int submit_search(int fd, const char *query){
    char want[512];
    expect_text(query,want,sizeof(want));
    char expr[1400];
    snprintf(expr,sizeof(expr),
        "(function(){var q='%s';var es=document.querySelectorAll('yt-button-container'),best=null;"
        "for(var i=0;i<es.length;i++){var e=es[i];"
        "var t=(e.innerText||'').replace(/\\s+/g,' ').trim().toLowerCase();if(t!==q)continue;"
        "var b=e.getBoundingClientRect();if(b.width<200||b.height<30)continue;"
        "var cx=Math.round(b.left+b.width/2),cy=Math.round(b.top+b.height/2);"
        "var h=document.elementFromPoint(cx,cy);"
        "if(!h||!(h===e||e.contains(h)||(h.contains&&h.contains(e))))continue;"
        "best={x:cx,y:cy};break;}"
        "return best?JSON.stringify(best):'';})()", want);
    char *r=eval_value(fd,expr,2500);
    if(r){
        const char *px=strstr(r,"\"x\":"); const char *py=strstr(r,"\"y\":");
        if(px&&py){
            int x=atoi(px+4), y=atoi(py+4);
            if(x>0&&y>0){
                TLOGF("[tvplay] jalankan pencarian via saran (%d,%d)\n", x, y);
                g_tap_site="saran"; cdp_tap(fd,x,y);
                free(r);
                return 0;
            }
        }
        free(r);
    }
    char map[6144];
    if(kb_fetch(fd,map,sizeof(map))==0 && kb_has(map,"TELUSURI") && kb_tap_mode(fd,map,"TELUSURI",0)==0)
        return 0;
    return -1;
}

/* Pastikan berada di BERANDA (#/). Di beranda kotak telusur selalu memfokuskan
   diri dan memunculkan papan tombol; di halaman hasil (#/search?) papan tombol
   kadang tersembunyi dan ketukan pada kotak tidak memunculkannya lagi.
   Dari #/search? satu BACK kembali ke beranda; BACK di beranda sendiri tidak
   menutup app (terverifikasi). Route lain (mis. #/results) tidak disentuh karena
   BACK di sana bisa menutup app YouTube TV. */
static int ensure_home(int fd){
    for(int i=0;i<4;i++){
        pstate s; memset(&s,0,sizeof(s));
        if(read_state(fd,&s)!=0) return -1;
        if(!on_watch(&s) && !strcmp(s.hash,"#/")) return 0;
        int safe = on_watch(&s) || !strncmp(s.hash,"#/search",8);
        if(!safe){
            if(getenv("TVPLAY_DEBUG"))
                TLOGF("[tvplay] beranda: route tidak dikenal (%s), jangan BACK\n", s.hash);
            return -1;
        }
        if(getenv("TVPLAY_DEBUG")) TLOGF("[tvplay] beranda: BACK dari %s\n", s.hash);
        send_back_key(fd);
        sleep_ms(600);
    }
    pstate s; memset(&s,0,sizeof(s));
    if(read_state(fd,&s)==0 && !on_watch(&s) && !strcmp(s.hash,"#/")) return 0;
    return -1;
}

/* Ketuk hasil pencarian ke-N (1-based, urutan atas-ke-bawah lalu kiri-ke-kanan).
   Default N=1 = kartu paling atas. Tidak ada patokan videoId: YouTube sering
   menampilkan upload lain untuk judul yang sama. */
static int pick_result_any(int fd, int tries, int delay_ms, char *outid, size_t cap){
    if(outid && cap) outid[0]=0;
    for(int i=0;i<tries;i++){
        if(i) sleep_ms(delay_ms);
        /* Kartu hasil YouTube TV TIDAK punya a[href] (terverifikasi), jadi
           dipilih lewat koordinat: kartu paling atas, lalu paling kiri. */
        char *r=eval_value(fd,
            "(function(){var ls=document.querySelectorAll('yt-lockup-view-model'),best=null,n=0;"
            "for(var i=0;i<ls.length;i++){var e=ls[i],b=e.getBoundingClientRect();"
            "if(b.width<300||b.height<180)continue;"
            "var cx=Math.round(b.left+b.width/2);"
            "var cy=Math.round(b.top+b.height*0.33);"
            "if(cy<170||cy>1030||cx<40||cx>1880)continue;"
            "var el=document.elementFromPoint(cx,cy);"
            "if(!el||!(el===e||e.contains(el)))continue;"
            "n++;"
            "if(!best||cy<best.y-40||(Math.abs(cy-best.y)<=40&&cx<best.x))best={x:cx,y:cy};}"
            "return best?JSON.stringify({x:best.x,y:best.y,n:n}):JSON.stringify({n:n});})()",2500);
        if(!r) continue;
        const char *px=strstr(r,"\"x\":"); const char *py=strstr(r,"\"y\":");
        int x=0,y=0;
        if(px&&py){ x=atoi(px+4); y=atoi(py+4); }
        free(r);
        if(x>0&&y>0){
            TLOGF("[tvplay] klik kartu hasil teratas di (%d,%d)\n", x, y);
            g_tap_site="hasil-teratas"; cdp_tap(fd,x,y);
            return 0;
        }
    }
    return -1;
}

static int wait_watch_any(int fd){
    /* Poll cepat agar reaksi setelah klik kartu lebih sat-set (dulu 24x220ms). */
    for(int i=0;i<40;i++){
        sleep_ms(120);
        pstate s; memset(&s,0,sizeof(s));
        if(read_state(fd,&s)==0 && watch_visible(&s)) return 0;
    }
    return -1;
}

/* Buka video lewat halaman pencarian YouTube TV: tanpa reload halaman, tanpa
   splash, metadata benar (route watch dibangun dari hasil yang diklik). */
static int open_watch_search(int fd, const char *id, const char *query){
    if(!query || !*query) return -1;

    for(int attempt=0; attempt<2; attempt++){
        /* percobaan ulang: bersihkan state pencarian. Di #/search? lebih
           stabil balik beranda dulu; dari route lain (Koleksi/Langganan/dll)
           jangan dipaksa BACK berbahaya — ensure_search_open klik panduan Telusuri. */
        if(attempt){
            pstate _st; memset(&_st,0,sizeof(_st)); read_state(fd,&_st);
            if(strstr(_st.hash,"search")) ensure_home(fd);
        }
        if(ensure_search_open(fd)!=0){
            if(getenv("TVPLAY_DEBUG"))
                TLOGF("[tvplay] pencarian: kotak telusur tidak siap (percobaan %d)\n", attempt+1);
            sleep_ms(500);
            continue;
        }
        if(kb_type_scan(fd,query,id,45)<0){ sleep_ms(400); continue; }
        if(submit_search(fd,query)!=0){
            if(getenv("TVPLAY_DEBUG")) TLOGF("[tvplay] pencarian: gagal menjalankan pencarian\n");
            continue;
        }
        /* tidak ada patokan videoId: putar hasil teratas.
           Hasil pencarian YouTube TV baru ter-render ~3-4 detik setelah
           submit, jadi tunggu sampai ~10 detik sebelum menyerah. */
        char gotid[16]={0};
        /* Poll cepat: hasil biasanya muncul ~1-3s setelah submit. Interval 120ms
           (dulu 400ms) supaya klik terjadi segera setelah kartu ter-render, tanpa
           memangkas window total (~7.2s). */
        if(pick_result_any(fd,60,120,gotid,sizeof(gotid))>=0 && wait_watch_any(fd)==0){
            pstate st; memset(&st,0,sizeof(st));
            if(read_state(fd,&st)==0 && on_watch(&st) && st.vid[0])
                snprintf(g_last_open_vid,sizeof(g_last_open_vid),"%s",st.vid);
            TLOGF("[tvplay] watch dibuka via hasil pencarian teratas (%s, tanpa reload)\n",
                    g_last_open_vid[0]?g_last_open_vid:"?");
            return 0;
        }
        /* pencarian bisa belum benar-benar dijalankan (belum ada hasil):
           tekan TELUSURI (=Enter) selama papan tombol masih tampil, lalu ulangi */
        {
            char kbmap[6144];
            if(kb_fetch(fd,kbmap,sizeof(kbmap))==0 && kb_has(kbmap,"TELUSURI")){
                TLOGF("[tvplay] belum ada hasil -> tekan TELUSURI (submit pencarian)\n");
                g_tap_site="TELUSURI"; kb_tap_mode(fd,kbmap,"TELUSURI",0);
                sleep_ms(300);
            }
        }
        if(pick_result_any(fd,30,120,gotid,sizeof(gotid))>=0 && wait_watch_any(fd)==0){
            pstate st; memset(&st,0,sizeof(st));
            if(read_state(fd,&st)==0 && on_watch(&st) && st.vid[0])
                snprintf(g_last_open_vid,sizeof(g_last_open_vid),"%s",st.vid);
            TLOGF("[tvplay] watch dibuka via hasil pencarian teratas (%s, tanpa reload)\n",
                    g_last_open_vid[0]?g_last_open_vid:"?");
            return 0;
        }
        if(getenv("TVPLAY_DEBUG")){
            char *d=eval_value(fd,
                "(function(){var ls=document.querySelectorAll('yt-lockup-view-model');"
                "return JSON.stringify({hash:location.hash,lockups:ls.length,"
                "txt:(document.body.innerText||'').replace(/\\s+/g,' ').slice(0,140)});})()",2500);
            if(d){ TLOGF("[tvplay] diagnosa hasil: %s\n", d); free(d); }
        }
        sleep_ms(400);
    }
    return -1;
}

/* reload ke beranda (bukan langsung ke route watch): route watch hasil reload
   hanya memasang player tanpa UI (layar hitam/blank), sedangkan beranda normal
   lalu kartu/pencarian membuka watch utuh. */
static int open_watch(int fd, const char *id, double pos, int quick){
    (void)id; (void)quick;
    pstate s; memset(&s,0,sizeof(s));
    read_state(fd,&s);
    static const char expr[] =
        "(function(){try{history.replaceState(null,'','#/');location.reload();return 'reload';}"
        "catch(e){return String(e);}})()";
    g_last_open_reload=0;
    if(getenv("TVPLAY_DEBUG")){
        pstate d; memset(&d,0,sizeof(d));
        if(read_state(fd,&d)==0) TLOGF("[tvplay] open_watch mulai: hash=%s wt=%d vid=%s\n", d.hash, d.wt, d.vid);
    }
    /* Cek kartu di beranda singkat saja: kalau tidak ada, jalur pencarian jauh
       lebih cepat daripada menunggu feed beranda (cold start). */
    int on_search = strstr(s.hash,"#/search")!=NULL;
    if(getenv("TVPLAY_DEBUG")) TLOGF("[tvplay] open_watch: hash awal=%s\n", s.hash);
    if(!on_search && open_watch_native(fd,id,pos,1)==0){
        TLOGF("[tvplay] halaman watch dibuka via kartu video target (tanpa reload, tanpa splash)\n");
        return 0;
    }
    if(getenv("TVPLAY_DEBUG")){
        pstate d; memset(&d,0,sizeof(d));
        if(read_state(fd,&d)==0) TLOGF("[tvplay] setelah kartu beranda: hash=%s wt=%d\n", d.hash, d.wt);
    }
    /* jalur kedua: halaman pencarian (tetap tanpa reload -> tanpa splash/black).
       Kadang kotak telusur belum siap tepat setelah kembali dari watch; beri
       jeda lalu coba lagi sebelum menyerah ke reload. */
    for(int t=0; t<3; t++){
        if(g_query_text && open_watch_search(fd,id,g_query_text)==0){
            TLOGF("[tvplay] halaman watch dibuka via hasil pencarian (tanpa reload, tanpa splash)\n");
            return 0;
        }
        if(t<2) sleep_ms(t==0?600:1200);
    }
    TLOGF("[tvplay] fallback reload dinonaktifkan (skip reload halaman)\n");
    return -1;
}

static volatile sig_atomic_t g_stop=0;
static void on_term(int sig){ (void)sig; g_stop=1; }
static void sleep_poll(int interval_s){
    for(int i=0;i<interval_s*2 && !g_stop;i++) sleep_ms(500);
}

/* PID bisa didaur ulang: verify cmdline sebelum menganggap itu watcher kita. */
static int watch_pid_is_ours(pid_t pid){
    char path[64], buf[2048];
    snprintf(path,sizeof(path),"/proc/%d/cmdline",(int)pid);
    FILE *f=fopen(path,"rb"); if(!f) return 0;
    size_t n=fread(buf,1,sizeof(buf)-1,f); fclose(f);
    if(n==0) return 0;
    buf[n]=0;
    for(size_t i=0;i<n;i++) if(!buf[i]) buf[i]=' ';
    return strstr(buf,"tvplay")!=NULL && strstr(buf,"watch")!=NULL;
}
static pid_t watch_running_pid(void){
    char b[32];
    if(!read_small_file(WATCH_PID_PATH,b,sizeof(b))) return 0;
    int pid=atoi(b);
    if(pid<=0) return 0;
    if(kill((pid_t)pid,0)!=0) return 0;
    if(!watch_pid_is_ours((pid_t)pid)) return 0;
    return (pid_t)pid;
}
static void watch_pid_clear(pid_t pid){
    char b[32];
    if(read_small_file(WATCH_PID_PATH,b,sizeof(b)) && atoi(b)==(int)pid) unlink(WATCH_PID_PATH);
}

static int cmd_watch_stop(void){
    pid_t pid=watch_running_pid();
    if(pid<=0){
        unlink(WATCH_PID_PATH);
        printf("watch: tidak sedang berjalan\n");
        return 0;
    }
    if(kill(pid,SIGTERM)!=0){
        fprintf(stderr,"error: gagal menghentikan watch (pid %d)\n",(int)pid);
        return 1;
    }
    for(int i=0;i<30;i++){
        sleep_ms(100);
        if(kill(pid,0)!=0) break;
    }
    unlink(WATCH_PID_PATH);
    printf("watch: dihentikan (pid %d)\n",(int)pid);
    return 0;
}

/* pengawal otomatis. Halaman YouTube TV kadang reload sendiri (kembali ke
   beranda) sehingga video + loop hilang tanpa disentuh. watch memantau ringan
   (1 roundtrip CDP per interval) lalu:
   - webview hidden (minimize)      -> wake + ensure halaman
   - video hilang / dur=0           -> muat ulang video terakhir di posisi terakhir
   - loop tersimpan on tapi player off -> pasang ulang loop
   - audio-only (laju frame <10fps) -> kill+launch (recover_foreground)
   - macet (tidak maju) saat playing -> muat ulang
   Pause dari user dianggap sengaja: tidak dilawan. */
static int cmd_watch(int *fdp, int *portp, int interval_s){
    if(interval_s<2) interval_s=5;
    if(interval_s>3600) interval_s=3600;
    pid_t other=watch_running_pid();
    if(other>0 && other!=getpid()){
        fprintf(stderr,"watch: sudah berjalan (pid %d) — hentikan dulu: tvplay watch stop\n",(int)other);
        return 3;
    }
    { char pb[32]; snprintf(pb,sizeof(pb),"%d",(int)getpid()); write_small_file(WATCH_PID_PATH,pb); }

    struct sigaction sa; memset(&sa,0,sizeof(sa));
    sa.sa_handler=on_term;
    sigaction(SIGINT,&sa,NULL); sigaction(SIGTERM,&sa,NULL);

    int fd=*fdp;
    char lastid[64]={0};
    if(read_small_file(LAST_VID_PATH,lastid,sizeof(lastid)) && !looks_like_video_id(lastid)) lastid[0]=0;
    double lastpos=saved_pos();
    double prev_t=-1; long prev_f=-1;
    int lowfps=0, stalled=0, polls=0, repairs=0;

    pstate s; memset(&s,0,sizeof(s));
    if(fd>=0 && read_state(fd,&s)==0){
        if(looks_like_video_id(s.vid)) strncpy(lastid,s.vid,sizeof(lastid)-1);
        if(s.dur>1.0 && s.t>0.5) lastpos=s.t;
    }
    fprintf(stderr,"[watch] mulai (interval %ds, video terakhir %s @ %.1f)\n",
        interval_s, lastid[0]?lastid:"-", lastpos);

    while(!g_stop){
        pstate st; memset(&st,0,sizeof(st));
        int r=(fd>=0)?read_state(fd,&st):-1;
        if(r<0){
            if(fd>=0){ close(fd); fd=-1; }
            fprintf(stderr,"[watch] koneksi CDP putus, sambung ulang...\n");
            int nfd=connect_cdp(1);
            if(nfd>=0 && ensure_youtube_page(&nfd)==0){
                fd=nfd; int p=get_port(); if(portp) *portp=p;
                fprintf(stderr,"[watch] tersambung lagi (port %d)\n", p);
            } else {
                if(nfd>=0) close(nfd);
                fprintf(stderr,"[watch] gagal menyambung, coba lagi nanti\n");
            }
            prev_t=-1; prev_f=-1; lowfps=0; stalled=0;
            sleep_poll(interval_s);
            continue;
        }

        int skip_prev=0;
        if(!strcmp(st.vis,"hidden")){
            fprintf(stderr,"[watch] webview hidden (minimize) -> wake\n");
            if(wake_screen(&fd,portp)==0) ensure_youtube_page(&fd);
            skip_prev=1; repairs++;
        } else if(looks_like_video_id(st.vid) && st.dur>1.0 && on_watch(&st)){
            strncpy(lastid,st.vid,sizeof(lastid)-1);
            if(st.paused==0 && st.t>0.5){
                lastpos=st.t;
                if(lastpos-saved_pos()>5.0 || saved_pos()-lastpos>5.0){
                    char pb[32]; snprintf(pb,sizeof(pb),"%.1f",lastpos); write_small_file(LAST_POS_PATH,pb);
                }
            }
            if(st.paused==0){
                if(prev_t>=0 && prev_f>=0 && st.frames>=0 && st.t>prev_t+0.3){
                    double rate=((double)(st.frames-prev_f))/(st.t-prev_t);
                    if(rate<10.0) lowfps++; else lowfps=0;
                } else lowfps=0;

                if(lowfps>=2){
                    fprintf(stderr,"[watch] audio-only (laju frame <10fps) -> front\n");
                    if(recover_foreground(&fd,portp,lastid,lastpos)==0) repairs++;
                    lowfps=0; skip_prev=1;
                } else if(prev_t>=0 && st.rs>=2 && st.t>1.0 && st.t-prev_t<0.05){
                    if(++stalled>=3){
                        fprintf(stderr,"[watch] macet (t tidak maju) -> muat ulang @ %.1f\n", lastpos);
                        load_at(fd,lastid,lastpos);
                        stalled=0; skip_prev=1; repairs++;
                    }
                } else stalled=0;
            } else {
                stalled=0;
                /* pause dari user: rs tetap 4 (data siap). paused + rs<3 = macet buffering
                   (sering terjadi setelah restart/load) -> aman di-resume. */
                if(st.paused==1 && st.dur>1.0){
                    if(st.rs>=0 && st.rs<3){
                        fprintf(stderr,"[watch] paused saat buffering (rs=%d) -> resume\n", st.rs);
                        char *rr=eval_value(fd,"(function(){try{var g=" PLAYER_JS ";if(g&&g.playVideo)g.playVideo();return 'ok';}catch(e){return String(e);}})()",3000);
                        if(rr) free(rr);
                        if(try_confirm_play(fd)) sleep_ms(300);
                        skip_prev=1; repairs++;
                    } else if(saved_loop()==1 && st.t>=st.dur-1.0){
                        fprintf(stderr,"[watch] video habis tapi tidak loop -> mulai ulang\n");
                        load_at(fd,lastid,0.0);
                        skip_prev=1; repairs++;
                    }
                }
            }

            if(saved_loop()==1 && st.loop!=1){
                if(apply_loop(fd,1)==0) fprintf(stderr,"[watch] loop dipasang ulang\n");
            }
        } else {
            if(!looks_like_video_id(lastid)){
                if(read_small_file(LAST_VID_PATH,lastid,sizeof(lastid)) && !looks_like_video_id(lastid)) lastid[0]=0;
            }
            if(looks_like_video_id(lastid)){
                int healthy = (st.paused==0 && st.t>0.5 && dur_valid(st.dur) && st.muted!=1 && !strcmp(st.vid,lastid));
                if(healthy){
                    /* Pemutar sehat tapi route bukan watch: JANGAN menulis
                       location.hash (YouTube TV mengabaikannya dan bisa memutar
                       audio di beranda). Biarkan sampai pengguna masuk watch. */
                    fprintf(stderr,"[watch] route bukan watch (hash=%s) tapi pemutar sehat -> biarkan\n", st.hash[0]?st.hash:"?");
                    if(saved_loop()==1 && st.loop!=1) apply_loop(fd,1);
                } else {
                    fprintf(stderr,"[watch] tidak di halaman watch (hash=%s) -> muat ulang %s @ %.1f\n",
                        st.hash[0]?st.hash:"?", lastid, lastpos);
                    if(load_at(fd,lastid,lastpos)!=0){
                        fprintf(stderr,"[watch] muat ulang gagal, coba front...\n");
                        recover_foreground(&fd,portp,lastid,lastpos);
                    } else {
                        if(try_confirm_play(fd)) sleep_ms(300);
                        if(picker_visible_cdp(fd)){ try_select_profile(fd); sleep_ms(500); }
                    }
                    if(saved_loop()==1) apply_loop(fd,1);
                    skip_prev=1; repairs++;
                }
            }
        }

        if(!skip_prev){ prev_t=st.t; prev_f=st.frames; }
        polls++;
        if((polls%24)==0){
            fprintf(stderr,"[watch] ok vid=%s t=%.1f/%.1f paused=%s loop=%s (perbaikan=%d)\n",
                st.vid, st.t, st.dur, (st.paused==1?"true":(st.paused==0?"false":"?")),
                (st.loop==1?"true":(st.loop==0?"false":"?")), repairs);
        }
        sleep_poll(interval_s);
    }
    fprintf(stderr,"[watch] berhenti (perbaikan=%d)\n", repairs);
    watch_pid_clear(getpid());
    if(fd>=0){ close(fd); fd=-1; }
    *fdp=fd;
    return 0;
}

static int cmd_simple(int fd, const char *js, const char *label){
    char *res=eval_value(fd, js, 10000);
    if(!res){ fprintf(stderr,"error: %s gagal\n", label); return 1; }
    printf("%s\n", res);
    int ok = (strcmp(res,"no")!=0 && strcmp(res,"null")!=0 && strstr(res,"ok\":false")==NULL);
    free(res);
    return ok?0:1;
}

/* next: pakai UI tombol transport native YouTube TV (>|), bukan videoId/API.
   Deteksi tombol [aria-label="Next"]; kalau belum ada, scroll kebawah 1x
   untuk memunculkan kontrol lalu klik. (prev dihapus: perilaku native tidak konsisten) */
static int cmd_next(int fd){
    int prev_loop = saved_loop();
    if(prev_loop < 0) prev_loop = 1;
    const char *label = "Next";
    TLOGF("[tvplay] %s via UI button\n", label);

    pstate before; memset(&before,0,sizeof(before));
    read_state(fd,&before);

    char expr[640];
    int clicked=0;

    /* deteksi tombol: ada/belum (berdasarkan elemen dengan rect) */
    snprintf(expr,sizeof(expr),
        "(function(){var lab='%s';"
        "var btn=Array.from(document.querySelectorAll('[aria-label=\"'+lab+'\"]')).find(function(b){var r=b.getBoundingClientRect();return r.width>0&&r.height>0;});"
        "if(!btn) return JSON.stringify({ok:false,err:'no_button'});"
        "var r=btn.getBoundingClientRect();"
        "return JSON.stringify({ok:true,x:Math.round(r.x+r.width/2),y:Math.round(r.y+r.height/2)});"
        "})()", label);

    char *r=eval_value(fd,expr,4000);
    int found = (r && strstr(r,"\"ok\":true")) ? 1 : 0;
    if(r) free(r);

    if(!found){
        /* tombol belum ada: scroll kebawah 1x untuk memunculkan, lalu deteksi ulang */
        fprintf(stderr,"[tvplay] tombol %s belum terlihat, scroll kebawah 1x\n", label);
        char *kd=cdp_call(fd,"Input.dispatchKeyEvent",
            "{\"type\":\"keyDown\",\"key\":\"ArrowDown\",\"code\":\"ArrowDown\",\"windowsVirtualKeyCode\":40,\"nativeVirtualKeyCode\":40}",3000);
        if(kd) free(kd);
        char *ku=cdp_call(fd,"Input.dispatchKeyEvent",
            "{\"type\":\"keyUp\",\"key\":\"ArrowDown\",\"code\":\"ArrowDown\",\"windowsVirtualKeyCode\":40,\"nativeVirtualKeyCode\":40}",3000);
        if(ku) free(ku);
        sleep_ms(800);
        char *r2=eval_value(fd,expr,4000);
        found = (r2 && strstr(r2,"\"ok\":true")) ? 1 : 0;
        if(r2) free(r2);
    }

    /* selalu scroll kebawah 1x untuk memunculkan kontrol, lalu tekan tombol */
    if(found){
        char *kd=cdp_call(fd,"Input.dispatchKeyEvent",
            "{\"type\":\"keyDown\",\"key\":\"ArrowDown\",\"code\":\"ArrowDown\",\"windowsVirtualKeyCode\":40,\"nativeVirtualKeyCode\":40}",3000);
        if(kd) free(kd);
        char *ku=cdp_call(fd,"Input.dispatchKeyEvent",
            "{\"type\":\"keyUp\",\"key\":\"ArrowDown\",\"code\":\"ArrowDown\",\"windowsVirtualKeyCode\":40,\"nativeVirtualKeyCode\":40}",3000);
        if(ku) free(ku);
        sleep_ms(500);
        /* baca posisi terbaru lalu klik */
        char *r3=eval_value(fd,expr,4000);
        int x=0,y=0;
        if(r3){
            if(strstr(r3,"\"ok\":true")){
                const char *px=strstr(r3,"\"x\":"); const char *py=strstr(r3,"\"y\":");
                if(px) x=atoi(px+4);
                if(py) y=atoi(py+4);
            }
            free(r3);
        }
        if(x>0 && y>0){
            char p[256];
            snprintf(p,sizeof(p),"{\"x\":%d,\"y\":%d,\"button\":\"left\",\"clickCount\":1,\"buttons\":0,\"type\":\"mouseMoved\"}",x,y);
            char *mr=cdp_call(fd,"Input.dispatchMouseEvent",p,5000); if(mr) free(mr);
            snprintf(p,sizeof(p),"{\"x\":%d,\"y\":%d,\"button\":\"left\",\"clickCount\":1,\"buttons\":1,\"type\":\"mousePressed\"}",x,y);
            mr=cdp_call(fd,"Input.dispatchMouseEvent",p,5000); if(mr) free(mr);
            snprintf(p,sizeof(p),"{\"x\":%d,\"y\":%d,\"button\":\"left\",\"clickCount\":0,\"buttons\":0,\"type\":\"mouseReleased\"}",x,y);
            mr=cdp_call(fd,"Input.dispatchMouseEvent",p,5000); if(mr) free(mr);
            clicked=1;
            printf("{\"ok\":true,\"via\":\"transport_button\",\"label\":\"%s\",\"x\":%d,\"y\":%d}\n", label, x, y);
        }
    }

    if(!clicked){
        fprintf(stderr,"error: tombol %s tidak ditemukan (setelah scroll)\n", label);
        printf("{\"ok\":false,\"err\":\"no_button\",\"label\":\"%s\"}\n", label);
        return 1;
    }

    /* tunggu transisi video */
    for(int i=0;i<15;i++){
        sleep_ms(400);
        pstate s; memset(&s,0,sizeof(s));
        if(read_state(fd,&s)==0){
            if(before.vid[0] && s.vid[0] && strcmp(s.vid,before.vid)!=0 && s.dur>1.0) break;
        }
    }
    pstate s; memset(&s,0,sizeof(s));
    if(read_state(fd,&s)==0)
        printf("vid=%s t=%.1f dur=%.1f paused=%s title=%s\n", s.vid, s.t, s.dur,
            (s.paused==1?"true":(s.paused==0?"false":"unknown")), s.title);

    if(saved_loop()==1) apply_loop(fd,1);
    printf("{\"repeat_restored\":true,\"prev_repeat\":%s}\n", prev_loop?"true":"false");
    return 0;
}

/* pilih kartu hasil pencarian ke-N tanpa mengetik ulang.
   Kalau sedang di halaman watch, BACK ke halaman hasil pencarian dulu. */

static int cmd_repeat(int fd, int argc, char **argv, int argi){
    const char *mode = (argi < argc) ? argv[argi] : "get";
    pstate s; memset(&s,0,sizeof(s));
    int st = read_state(fd,&s);

    if(!strcmp(mode,"get") || !strcmp(mode,"status")){
        if(st<0){ fprintf(stderr,"error: gagal baca status repeat\n"); return 1; }
        if(s.loop<0){ printf("{\"ok\":false,\"err\":\"no getLoopVideo\"}\n"); return 1; }
        printf("{\"ok\":true,\"repeat\":%s}\n", s.loop==1?"true":"false");
        return 0;
    }
    int want = -1; /* 1=on,0=off,2=toggle */
    if(!strcmp(mode,"on")||!strcmp(mode,"1")||!strcmp(mode,"true")) want=1;
    else if(!strcmp(mode,"off")||!strcmp(mode,"0")||!strcmp(mode,"false")) want=0;
    else if(!strcmp(mode,"toggle")) want=2;
    else { fprintf(stderr,"error: repeat harus get|on|off|toggle\n"); return 2; }

    if(want==2) want = (st==0 && s.loop==1) ? 0 : 1;
    int rc = apply_loop(fd, want);
    if(rc!=0){ fprintf(stderr,"error: gagal set repeat\n"); return 1; }
    write_small_file(LOOP_PATH, want?"1":"0");   /* state tersimpan, dipakai play/ensure/resume */
    if(read_state(fd,&s)!=0) s.loop=want;
    printf("{\"ok\":true,\"repeat\":%s}\n", s.loop==1?"true":"false");
    return 0;
}

static int parse_seek_seconds(const char *s, double *out, int *is_relative){
    /* returns 1 on ok. accepts: +12, -12, 12, 90, 1:30, 01:02:03, +1:30, -0:12 */
    if(!s || !*s) return 0;
    int rel = 0;
    const char *p = s;
    if(*p=='+'){ rel = 1; p++; }
    else if(*p=='-'){ rel = -1; p++; }
    if(!*p) return 0;
    /* check mm:ss or hh:mm:ss */
    if(strchr(p,':')){
        double parts[3]={0,0,0}; int n=0;
        const char *q=p;
        while(*q && n<3){
            char *end=NULL; double v=strtod(q,&end);
            if(end==q) return 0;
            parts[n++]=v;
            q=end;
            if(*q==':'){ q++; continue; }
            break;
        }
        if(*q!='\0' || n<2) return 0;
        double sec=0;
        if(n==2) sec = parts[0]*60.0 + parts[1];
        else sec = parts[0]*3600.0 + parts[1]*60.0 + parts[2];
        if(rel<0) sec = -sec;
        *out = sec;
        *is_relative = (rel!=0);
        return 1;
    }
    char *end=NULL; double v=strtod(p,&end);
    if(!end || *end!='\0') return 0;
    if(rel<0) v = -v;
    *out = v;
    *is_relative = (rel!=0);
    return 1;
}

static int cmd_seek(int fd, int argc, char **argv, int argi, int mode){
    /* mode: 0=seek (arg determines rel/abs), 1=back (force negative relative), 2=fwd (force positive relative) */
    double delta=0; int is_rel=0;
    if(mode==1 || mode==2){
        double n = 10.0;
        if(argi < argc){
            if(!parse_seek_seconds(argv[argi], &n, &is_rel)){
                fprintf(stderr,"error: detik tidak valid: %s\n", argv[argi]); return 2;
            }
            if(n<0) n = -n; /* ambil magnitudo */
        }
        delta = (mode==1) ? -n : n;
        is_rel = 1;
    } else {
        if(argi >= argc){ fprintf(stderr,"error: butuh argumen detik (contoh: -12, +30, 90, 1:30)\n"); return 2; }
        if(!parse_seek_seconds(argv[argi], &delta, &is_rel)){
            fprintf(stderr,"error: detik tidak valid: %s\n", argv[argi]); return 2;
        }
        /* plain number without sign => absolute */
    }

    char expr[768];
    if(is_rel){
        snprintf(expr,sizeof(expr),
            "(function(){try{var g=" PLAYER_JS ";if(!g) return JSON.stringify({ok:false,err:'no player'});"
            "var cur=(typeof g.getCurrentTime==='function')?g.getCurrentTime():0;"
            "var dur=(typeof g.getDuration==='function')?g.getDuration():0;"
            "var target=cur+(%0.3f); if(target<0) target=0; if(dur>0 && target>dur-0.5) target=Math.max(0,dur-0.5);"
            "if(typeof g.seekTo==='function') g.seekTo(target); else return JSON.stringify({ok:false,err:'no seekTo'});"
            "return JSON.stringify({ok:true,from:cur,to:target,dur:dur,rel:%0.3f});"
            "}catch(e){return JSON.stringify({ok:false,err:String(e).slice(0,120)});}})()", delta, delta);
    } else {
        snprintf(expr,sizeof(expr),
            "(function(){try{var g=" PLAYER_JS ";if(!g) return JSON.stringify({ok:false,err:'no player'});"
            "var cur=(typeof g.getCurrentTime==='function')?g.getCurrentTime():0;"
            "var dur=(typeof g.getDuration==='function')?g.getDuration():0;"
            "var target=(%0.3f); if(target<0) target=0; if(dur>0 && target>dur-0.5) target=Math.max(0,dur-0.5);"
            "if(typeof g.seekTo==='function') g.seekTo(target); else return JSON.stringify({ok:false,err:'no seekTo'});"
            "return JSON.stringify({ok:true,from:cur,to:target,dur:dur,abs:%0.3f});"
            "}catch(e){return JSON.stringify({ok:false,err:String(e).slice(0,120)});}})()", delta, delta);
    }

    char *r=eval_value(fd, expr, 4000);
    if(!r){ fprintf(stderr,"error: gagal seek\n"); return 1; }
    printf("%s\n", r);
    int rc = json_ok(r) ? 0 : 1;
    /* confirm actual position */
    if(rc==0 && getenv("TVPLAY_DEBUG")){
        sleep_ms(250);
        pstate s;
        if(read_state(fd,&s)==0){
            TLOGF("[tvplay] pos now t=%.1f/%.1f paused=%s\n", s.t, s.dur, (s.paused==1?"true":(s.paused==0?"false":"unknown")));
        }
    }
    free(r);
    return rc;
}

/* Perintah yang memerlukan koneksi CDP. status/port/vol/mute sengaja tidak
   termasuk: jalur diagnosa/read-only tidak boleh menyalakan TizenBrew. */
static int cmd_needs_cdp(const char *cmd){
    return !strcmp(cmd,"play")||!strcmp(cmd,"ensure")||!strcmp(cmd,"resume")||
           !strcmp(cmd,"front")||!strcmp(cmd,"watch")||!strcmp(cmd,"repeat")||
           !strcmp(cmd,"loop")||!strcmp(cmd,"seek")||!strcmp(cmd,"pause")||
           !strcmp(cmd,"stop")||!strcmp(cmd,"back")||!strcmp(cmd,"rewind")||
           !strcmp(cmd,"fwd")||!strcmp(cmd,"forward")||!strcmp(cmd,"ff")||
           !strcmp(cmd,"next")||!strcmp(cmd,"on")||!strcmp(cmd,"off");
}

/* Single-instance lock: kalau sudah ada proses tvplay lain, langsung keluar. */
static void acquire_instance_lock(void){
    int lfd=open(INSTANCE_LOCK_PATH, O_RDWR|O_CREAT, 0600);
    if(lfd<0) die2("lock open", strerror(errno));
    if(flock(lfd, LOCK_EX|LOCK_NB)!=0){
        if(errno==EWOULDBLOCK||errno==EAGAIN) _exit(0);
        die2("lock", strerror(errno));
    }
    /* simpan PID untuk diagnosa; fd sengaja dibiarkan terbuka sampai proses exit */
    char pb[32]; int n=snprintf(pb,sizeof(pb),"%d\n",(int)getpid());
    if(ftruncate(lfd,0)==0){ ssize_t _w=write(lfd,pb,(size_t)n); (void)_w; }
}

int main(int argc, char **argv){
    signal(SIGPIPE, SIG_IGN);
    resolve_host();
    const char *envp=getenv("TV_CDP_PORT");
    if(envp&&*envp){ g_port=atoi(envp); write_cache_port(g_port); }
    const char *envd=getenv("TV_DMR_PORT"); if(envd&&*envd) TV_DMR_PORT=atoi(envd);
    const char *envl=getenv("TVPLAY_REPEAT");
    if(envl && *envl) OPT_LOOP = (!strcmp(envl,"1")||!strcmp(envl,"on")||!strcmp(envl,"true")) ? 1 : 0;
    const char *envq=getenv("TVPLAY_QUIET");
    if(envq && *envq && strcmp(envq,"0")) g_quiet=1;
    /* flag global -q/--quiet (boleh di mana saja) */
    { int w=1; for(int i=1;i<argc;i++){ if(!strcmp(argv[i],"-q")||!strcmp(argv[i],"--quiet")) g_quiet=1; else argv[w++]=argv[i]; } argc=w; }
    if(argc>=2 && (!strcmp(argv[1],"-h")||!strcmp(argv[1],"--help"))){ usage(); return 0; }
    /* single-instance: jika sudah ada tvplay lain berjalan, langsung keluar */
    acquire_instance_lock();

    /* decide command */
    const char *cmd="play";
    int argi=1;
    if(argc>=2){
        if(!strcmp(argv[1],"play")||!strcmp(argv[1],"status")||!strcmp(argv[1],"pause")||!strcmp(argv[1],"resume")||
           !strcmp(argv[1],"stop")||!strcmp(argv[1],"port")||!strcmp(argv[1],"vol")||!strcmp(argv[1],"volume")||
           !strcmp(argv[1],"mute")||!strcmp(argv[1],"repeat")||!strcmp(argv[1],"loop")||
           !strcmp(argv[1],"seek")||!strcmp(argv[1],"back")||!strcmp(argv[1],"rewind")||
           !strcmp(argv[1],"fwd")||!strcmp(argv[1],"forward")||!strcmp(argv[1],"ff")||
           !strcmp(argv[1],"ensure")||!strcmp(argv[1],"wake")||!strcmp(argv[1],"front")||
           !strcmp(argv[1],"watch")||!strcmp(argv[1],"next")||
           !strcmp(argv[1],"on")||!strcmp(argv[1],"off")){
            cmd=argv[1]; argi=2;
            if(!strcmp(cmd,"wake")) cmd="ensure";
        } else {
            /* treat all args as query */
            cmd="play"; argi=1;
        }
    } else {
        usage(); return 1;
    }

    if(!strcmp(cmd,"port")){
        int p=get_port();
        if(p<=0){ fprintf(stderr,"error: port tidak ditemukan\n"); return 1; }
        printf("%d\n",p); return 0;
    }

    /* volume/mute lewat UPnP (tidak perlu CDP/YouTube) */
    if(!strcmp(cmd,"watch") && argi<argc && !strcmp(argv[argi],"stop")) return cmd_watch_stop();

    /* guard + pid sedini mungkin agar dua instance tidak balapan */
    if(!strcmp(cmd,"watch")){
        pid_t other=watch_running_pid();
        if(other>0 && other!=getpid()){
            fprintf(stderr,"watch: sudah berjalan (pid %d) — hentikan dulu: tvplay watch stop\n",(int)other);
            return 3;
        }
        if(other<=0) unlink(WATCH_PID_PATH); /* file basi: PID mati / bukan watcher */
        char pb[32]; snprintf(pb,sizeof(pb),"%d",(int)getpid());
        write_small_file(WATCH_PID_PATH,pb);
    }

    if(!strcmp(cmd,"on")||!strcmp(cmd,"off")) return cmd_power(!strcmp(cmd,"on"));
    if(!strcmp(cmd,"vol")||!strcmp(cmd,"volume")) return cmd_vol(argc, argv, argi);
    if(!strcmp(cmd,"mute")) return cmd_mute(argc, argv, argi);

    /* flag play/watch: -r/--repeat/--loop */
    if(!strcmp(cmd,"play")||!strcmp(cmd,"watch")){
        int w=argi;
        for(int i=argi;i<argc;i++){
            if(!strcmp(argv[i],"-r")||!strcmp(argv[i],"--repeat")||!strcmp(argv[i],"--loop")) OPT_LOOP=1;
            else argv[w++]=argv[i];
        }
        argc=w;
    }

    /* Port CDP mati? Jalankan ensure dulu lalu lanjut perintah yang diminta.
       ensure sudah melakukan launch + modul + restore + loop, jadi pemanggil
       berikutnya tinggal memakai fd-nya. Hindari rekursi untuk cmd=ensure. */
    int fd=-1, port=0;
    if(cmd_needs_cdp(cmd) && strcmp(cmd,"ensure")){
        int cached=get_port();
        if(cached<=0 || !port_alive(cached)){
            TLOGF("[tvplay] port CDP mati -> ensure dulu, lalu lanjut %s\n", cmd);
            int erc=1;
            for(int attempt=0; attempt<3; attempt++){
                if(attempt>0){
                    TLOGF("[tvplay] ensure preflight retry %d/2...\n", attempt);
                    if(fd>=0){ close(fd); fd=-1; }
                    sleep_ms(800);
                }
                erc=cmd_ensure(&fd);
                if(fd>=0) break; /* fd valid: lanjut (rc bisa 4=state belum ok, tapi koneksi ada) */
            }
            if(fd<0){
                /* fallback: coba jalur connect_cdp biasa (auto_launch) daripada gagal total */
                TLOGF("[tvplay] ensure preflight gagal (rc=%d), fallback connect_cdp biasa\n", erc);
            } else {
                port=get_port();
                if(port<=0) port=cached;
                g_port=port;
                if(getenv("TVPLAY_DEBUG")) TLOGF("[tvplay] ensure preflight rc=%d, lanjut %s (port=%d)\n", erc, cmd, port);
            }
        }
    }

    int auto_launch = (!strcmp(cmd,"play")||!strcmp(cmd,"ensure")||!strcmp(cmd,"resume")||!strcmp(cmd,"front")||!strcmp(cmd,"watch")||!strcmp(cmd,"next"));
    if(fd<0) fd=connect_cdp(auto_launch);
    if(fd<0){ if(!strcmp(cmd,"watch")) watch_pid_clear(getpid()); return 1; }
    if(port<=0) port=get_port();
    TMARK("main:get_port");

    /* minimize = webview hidden: bangunkan dulu untuk perintah yang butuh playback */
    if(!strcmp(cmd,"play")||!strcmp(cmd,"ensure")||!strcmp(cmd,"resume")||!strcmp(cmd,"watch")||!strcmp(cmd,"next")||!strcmp(cmd,"prev")){
        if(wake_screen(&fd,&port)!=0){
            fprintf(stderr,"error: gagal membangunkan webview (minimize?)\n");
            if(!strcmp(cmd,"watch")) watch_pid_clear(getpid());
            close(fd); return 1;
        }
    }

    /* play/ensure: pastikan modul YouTube aktif (bisa klik kartu TizenTube).
       Cold start TV bisa menolak klik pertama / target page berganti: retry
       dengan reconnect CDP sebelum menyerah. */
    if(!strcmp(cmd,"play")||!strcmp(cmd,"ensure")||!strcmp(cmd,"watch")||!strcmp(cmd,"next")||!strcmp(cmd,"prev")){
        int yt_ok=0;
        for(int attempt=0; attempt<2; attempt++){
            if(attempt>0){
                TLOGF("[tvplay] ensure halaman YouTube retry 1/1...\n");
                if(reconnect_cdp(&fd,&port)!=0) break;
            }
            if(ensure_youtube_page(&fd)==0){ yt_ok=1; break; }
        }
        if(!yt_ok){
            fprintf(stderr,"error: gagal memastikan halaman YouTube aktif\n");
            if(!strcmp(cmd,"watch")) watch_pid_clear(getpid());
            if(fd>=0) close(fd);
            return 1;
        }
    }

    int rc=0;
    if(!strcmp(cmd,"status")){
        rc=cmd_status(fd);
    } else if(!strcmp(cmd,"ensure")){
        rc=cmd_ensure(&fd);
    } else if(!strcmp(cmd,"front")){
        rc=cmd_front(&fd,&port);
    } else if(!strcmp(cmd,"watch")){
        int iv = (argi<argc) ? atoi(argv[argi]) : 5;
        rc=cmd_watch(&fd,&port,iv);
    } else if(!strcmp(cmd,"pause")){
        rc=cmd_simple(fd,
            "(function(){try{"
            "var g=" PLAYER_JS ";"
            "if(g&&g.pauseVideo) g.pauseVideo();"
            "var vs=document.querySelectorAll('video'); for(var i=0;i<vs.length;i++){try{vs[i].pause();}catch(e){}}"
            "var v=document.querySelector('video');"
            "if(v) return v.paused?'paused':'playing';"
            "if(g&&g.pauseVideo) return 'paused';"
            "return 'no';"
            "}catch(e){return 'err:'+String(e).slice(0,80);}})()","pause");
    } else if(!strcmp(cmd,"resume")){
        rc=cmd_simple(fd,
            "(function(){try{"
            "var g=" PLAYER_JS ";"
            "if(g&&g.playVideo) g.playVideo();"
            "var vs=document.querySelectorAll('video'); for(var i=0;i<vs.length;i++){try{if(vs[i].paused) vs[i].play();}catch(e){}}"
            "var v=document.querySelector('video');"
            "if(v) return v.paused?'paused':'playing';"
            "if(g&&g.playVideo) return 'playing';"
            "return 'no';"
            "}catch(e){return 'err:'+String(e).slice(0,80);}})()","resume");
        if(rc==0) apply_loop(fd, OPT_LOOP);
    } else if(!strcmp(cmd,"stop")){
        rc=cmd_simple(fd,
            "(function(){try{"
            "var g=" PLAYER_JS ";"
            "if(g&&g.stopVideo) g.stopVideo(); else if(g&&g.pauseVideo) g.pauseVideo();"
            "var vs=document.querySelectorAll('video'); for(var i=0;i<vs.length;i++){try{vs[i].pause();}catch(e){}}"
            "var v=document.querySelector('video');"
            "if(v) return (v.paused||v.ended)?'stopped':'playing';"
            "if(g&&(g.stopVideo||g.pauseVideo)) return 'stopped';"
            "return 'no';"
            "}catch(e){return 'err:'+String(e).slice(0,80);}})()","stop");
    } else if(!strcmp(cmd,"next")){
        rc=cmd_next(fd);
    } else if(!strcmp(cmd,"repeat")||!strcmp(cmd,"loop")){
        rc=cmd_repeat(fd, argc, argv, argi);
    } else if(!strcmp(cmd,"seek")){
        rc=cmd_seek(fd, argc, argv, argi, 0);
    } else if(!strcmp(cmd,"back")||!strcmp(cmd,"rewind")){
        rc=cmd_seek(fd, argc, argv, argi, 1);
    } else if(!strcmp(cmd,"fwd")||!strcmp(cmd,"forward")||!strcmp(cmd,"ff")){
        rc=cmd_seek(fd, argc, argv, argi, 2);
    } else if(!strcmp(cmd,"play")){
        if(argi>=argc){ fprintf(stderr,"error: butuh judul/id/url\n"); usage(); close(fd); return 1; }
        /* join remaining args as query */
        char query[1024]; query[0]=0;
        for(int i=argi;i<argc;i++){
            if(i>argi) strncat(query," ",sizeof(query)-strlen(query)-1);
            strncat(query,argv[i],sizeof(query)-strlen(query)-1);
        }
        rc=cmd_play(&fd,&port,query);
    } else {
        usage(); rc=1;
    }
    close(fd);
    return rc;
}
