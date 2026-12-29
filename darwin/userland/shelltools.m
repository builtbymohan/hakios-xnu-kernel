/* shelltools: screenshot/record/ps/top/hexdump/strings/sysctl/ping/netstat/unzip/tar/sqlite3/curl/wget/plutil/defaults/battery */
#import <Foundation/Foundation.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#include <signal.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/socket.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <sqlite3.h>
#include <zlib.h>
typedef unsigned int io_object_t; typedef io_object_t io_service_t; typedef io_object_t io_connect_t;
typedef int IOReturn; typedef unsigned int mach_port_t;
extern CFMutableDictionaryRef IOServiceMatching(const char*);
extern io_service_t IOServiceGetMatchingService(mach_port_t, CFDictionaryRef);
extern IOReturn IOServiceOpen(io_service_t, mach_port_t, unsigned int, io_connect_t*);
extern IOReturn IOServiceClose(io_connect_t);
extern IOReturn IOObjectRelease(io_object_t);
extern IOReturn IOConnectCallMethod(io_connect_t, unsigned int, const unsigned long long*, unsigned int, const void*, size_t, unsigned long long*, unsigned int*, void*, size_t*);
extern mach_port_t mach_task_self(void);
extern int proc_listpids(unsigned int, unsigned int, void*, int);
extern int proc_name(int, void*, unsigned int);
#define PROC_ALL_PIDS 1
static const char*base(const char*p){const char*s=strrchr(p,'/');return s?s+1:p;}

static int capture(unsigned char**outp, unsigned long long*w, unsigned long long*h){
 io_service_t svc=IOServiceGetMatchingService(0, IOServiceMatching("IOMobileFramebuffer"));
 if(!svc){fprintf(stderr,"screenshot: no IOMobileFramebuffer\n");return 1;}
 io_connect_t conn=0; IOReturn r=IOServiceOpen(svc,mach_task_self(),0,&conn); IOObjectRelease(svc);
 if(r){fprintf(stderr,"screenshot: IOServiceOpen %d\n",r);return 1;}
 size_t cap=2000ULL*3000*4; unsigned char*buf=malloc(cap); size_t done=0; unsigned long long W=0,H=0;
 while(1){ unsigned long long in[1]={done}; unsigned long long scalars[4]={0,0,0,0}; unsigned int sc=4; size_t outSize=2048; /* inline MIG chunk: descriptor path returned zeros */
  if(done+outSize>cap) outSize=cap-done;
  r=IOConnectCallMethod(conn,200,in,1,NULL,0,scalars,&sc,buf+done,&outSize);
  if(r)break; W=scalars[0]; H=scalars[1]; unsigned long long bytes=sc>3?scalars[3]:outSize;
  if(bytes==0)break; done+=bytes; if(W&&H&&done>=W*H*4)break; }
 IOServiceClose(conn);
 if(r){fprintf(stderr,"screenshot: capture selector200 failed %d done=%zu\n",r,done);free(buf);return 1;}
 fprintf(stderr,"screenshot: done=%zu %llux%llu first=%02x%02x%02x%02x mid=%02x%02x%02x%02x\n",done,W,H,buf[0],buf[1],buf[2],buf[3],buf[done/2],buf[done/2+1],buf[done/2+2],buf[done/2+3]);
 unsigned long long scalars[2]={W,H};
 *outp=buf;*w=scalars[0];*h=scalars[1]; return 0;
}
static int write_ppm(const char*path,unsigned char*bgra,unsigned long long w,unsigned long long h){
 FILE*f=fopen(path,"wb"); if(!f){perror(path);return 1;}
 fprintf(f,"P6\n%llu %llu\n255\n",w,h);
 for(unsigned long long i=0;i<w*h;i++){unsigned char rgb[3]={bgra[i*4+2],bgra[i*4+1],bgra[i*4]};fwrite(rgb,1,3,f);}
 fclose(f); printf("%s %llux%llu\n",path,w,h); return 0;
}
static int a_screenshot(int argc,char**argv){
 const char*path=argc>1?argv[1]:"/private/var/tmp/screenshot.ppm";
 unsigned char*buf;unsigned long long w,h; if(capture(&buf,&w,&h))return 1;
 int rc=write_ppm(path,buf,w,h); free(buf); return rc;
}
static int a_record(int argc,char**argv){
 int secs=argc>1?atoi(argv[1]):5; const char*dir=argc>2?argv[2]:"/private/var/tmp/record";
 mkdir(dir,0755); int frames=0; time_t end=time(NULL)+secs;
 while(time(NULL)<end){unsigned char*buf;unsigned long long w,h;if(capture(&buf,&w,&h))return 1;
  char path[1024];snprintf(path,sizeof path,"%s/frame%04d.ppm",dir,frames++);
  write_ppm(path,buf,w,h);free(buf);usleep(100000);}
 printf("recorded %d frames to %s (PPM sequence, ~10fps)\n",frames,dir);return 0;
}
static int a_ps(int argc,char**argv){(void)argc;(void)argv;
 int cap=proc_listpids(PROC_ALL_PIDS,0,NULL,0); int*pids=malloc(cap+4096);
 int n=proc_listpids(PROC_ALL_PIDS,0,pids,cap+4096)/sizeof(int);
 printf("  PID NAME\n");
 for(int i=0;i<n;i++){if(pids[i]<=0)continue;char name[256]={0};proc_name(pids[i],name,sizeof name);printf("%5d %s\n",pids[i],name);}
 free(pids);return 0;
}
static int a_top(int argc,char**argv){int secs=argc>1?atoi(argv[1]):3;
 for(int s=0;s<secs;s++){printf("\033[H\033[J");a_ps(0,NULL);fflush(stdout);sleep(1);}return 0;
}
static int a_hexdump(int argc,char**argv){
 FILE*f=argc>1?fopen(argv[1],"rb"):stdin; if(!f){perror(argv[1]);return 1;}
 unsigned char buf[16];size_t n;unsigned long long off=0;
 while((n=fread(buf,1,16,f))>0){printf("%08llx  ",off);
  for(size_t i=0;i<16;i++)printf(i<n?"%02x ":"   ",buf[i]);
  printf(" |");for(size_t i=0;i<n;i++)printf("%c",buf[i]>=32&&buf[i]<127?buf[i]:'.');printf("|\n");off+=n;}
 if(f!=stdin)fclose(f);return 0;
}
static int a_strings(int argc,char**argv){
 FILE*f=argc>1?fopen(argv[1],"rb"):stdin; if(!f){perror(argv[1]);return 1;}
 int c;char buf[4096];int len=0;
 while((c=fgetc(f))!=EOF){if(c>=32&&c<127){if(len<4000)buf[len++]=c;}
  else{if(len>=4){buf[len]=0;printf("%s\n",buf);}len=0;}}
 if(f!=stdin)fclose(f);return 0;
}
static int a_sysctl(int argc,char**argv){
 if(argc<2){printf("usage: sysctl name [name...]  e.g. hw.model kern.osrelease machdep.cpu.brand_string\n");return 1;}
 int rc=0;
 for(int i=1;i<argc;i++){char buf[1024];size_t len=sizeof buf;
  if(sysctlbyname(argv[i],buf,&len,NULL,0)==0){
   int printable=1;for(size_t k=0;k<len&&buf[k];k++)if(buf[k]<32||buf[k]>126)printable=0;
   if(printable&&len>1)printf("%s: %s\n",argv[i],buf);
   else if(len==4)printf("%s: %d\n",argv[i],*(int*)buf);
   else if(len==8)printf("%s: %lld\n",argv[i],*(long long*)buf);
   else printf("%s: (%zu bytes)\n",argv[i],len);
  }else{printf("%s: %s\n",argv[i],strerror(errno));rc=1;}}
 return rc;
}
static int a_ping(int argc,char**argv){
 if(argc<2){printf("usage: ping host [port]\n");return 1;}
 const char*port=argc>2?argv[2]:"80";
 struct addrinfo hints={0},*res;hints.ai_socktype=SOCK_STREAM;
 if(getaddrinfo(argv[1],port,&hints,&res)){fprintf(stderr,"ping: cannot resolve %s\n",argv[1]);return 1;}
 for(int i=0;i<4;i++){struct timespec a,b;clock_gettime(CLOCK_MONOTONIC,&a);
  int s=socket(res->ai_family,SOCK_STREAM,0);
  struct timeval tv={2,0};setsockopt(s,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof tv);setsockopt(s,SOL_SOCKET,SO_SNDTIMEO,&tv,sizeof tv);
  int r=connect(s,res->ai_addr,res->ai_addrlen);clock_gettime(CLOCK_MONOTONIC,&b);close(s);
  double ms=(b.tv_sec-a.tv_sec)*1000.0+(b.tv_nsec-a.tv_nsec)/1e6;
  printf("tcp %s:%s %s %.1f ms\n",argv[1],port,r==0?"open":"failed",ms);sleep(1);}
 freeaddrinfo(res);return 0;
}
static int a_netstat(int argc,char**argv){(void)argc;(void)argv;
 struct ifaddrs*list;if(getifaddrs(&list))return 1;
 for(struct ifaddrs*p=list;p;p=p->ifa_next){if(!p->ifa_addr)continue;
  char buf[128]={0};
  if(p->ifa_addr->sa_family==AF_INET)inet_ntop(AF_INET,&((struct sockaddr_in*)p->ifa_addr)->sin_addr,buf,sizeof buf);
  else if(p->ifa_addr->sa_family==AF_INET6)inet_ntop(AF_INET6,&((struct sockaddr_in6*)p->ifa_addr)->sin6_addr,buf,sizeof buf);
  else continue;
  printf("%-12s %s %s\n",p->ifa_name,p->ifa_flags&IFF_UP?"up":"down",buf);}
 freeifaddrs(list);return 0;
}
static int a_fetch(int argc,char**argv){
 const char*url=NULL;const char*out=NULL;
 for(int i=1;i<argc;i++){if(!strcmp(argv[i],"-o")&&i+1<argc)out=argv[++i];else if(argv[i][0]!='-')url=argv[i];}
 if(!url){printf("usage: curl [-o file] URL\n");return 1;}
 @autoreleasepool{
  NSURL*u=[NSURL URLWithString:[NSString stringWithUTF8String:url]];
  NSError*e=nil;NSData*d=[NSData dataWithContentsOfURL:u options:0 error:&e];
  if(!d){fprintf(stderr,"fetch: %s\n",[[e localizedDescription]UTF8String]);return 1;}
  if(out){[d writeToFile:[NSString stringWithUTF8String:out] atomically:NO];printf("%s %lu bytes\n",out,(unsigned long)[d length]);}
  else fwrite([d bytes],1,[d length],stdout);
 }return 0;
}
static int a_sqlite3(int argc,char**argv){
 if(argc<2){printf("usage: sqlite3 db [sql]\n");return 1;}
 sqlite3*db;if(sqlite3_open(argv[1],&db)){fprintf(stderr,"sqlite3: %s\n",sqlite3_errmsg(db));return 1;}
 const char*sql=argc>2?argv[2]:".tables";
 if(!strcmp(sql,".tables"))sql="SELECT name FROM sqlite_master WHERE type='table'";
 sqlite3_stmt*st=NULL;int rc=sqlite3_prepare_v2(db,sql,-1,&st,NULL);
 if(rc==0){while(sqlite3_step(st)==100){int cols=sqlite3_column_count(st);for(int i=0;i<cols;i++){const unsigned char*t=sqlite3_column_text(st,i);printf("%s%s",i?"|":"",t?(const char*)t:"NULL");}printf("%c",10);}sqlite3_finalize(st);}
 if(rc)fprintf(stderr,"sqlite3: %s%c",sqlite3_errmsg(db),10);
 sqlite3_close(db);return rc?1:0;
}
static int a_plutil(int argc,char**argv){
 if(argc<2){printf("usage: plutil file.plist\n");return 1;}
 @autoreleasepool{
  NSData*d=[NSData dataWithContentsOfFile:[NSString stringWithUTF8String:argv[1]]];
  if(!d){fprintf(stderr,"plutil: cannot read %s\n",argv[1]);return 1;}
  NSError*e=nil;id obj=[NSPropertyListSerialization propertyListWithData:d options:0 format:NULL error:&e];
  if(!obj){fprintf(stderr,"plutil: %s\n",[[e localizedDescription]UTF8String]);return 1;}
  printf("%s\n",[[obj description]UTF8String]);
 }return 0;
}
static int a_defaults(int argc,char**argv){
 if(argc<3){printf("usage: defaults read domain [key] | defaults write domain key value\n");return 1;}
 @autoreleasepool{
  NSString*dom=[NSString stringWithUTF8String:argv[2]];
  NSUserDefaults*ud=[[NSUserDefaults alloc]initWithSuiteName:dom];
  if(!strcmp(argv[1],"read")){
   if(argc>3){id v=[ud objectForKey:[NSString stringWithUTF8String:argv[3]]];printf("%s\n",v?[[v description]UTF8String]:"(null)");}
   else printf("%s\n",[[[ud dictionaryRepresentation]description]UTF8String]);
  }else if(!strcmp(argv[1],"write")&&argc>4){
   [ud setObject:[NSString stringWithUTF8String:argv[4]] forKey:[NSString stringWithUTF8String:argv[3]]];[ud synchronize];printf("written\n");
  }else{printf("usage: defaults read|write domain key [value]\n");return 1;}
 }return 0;
}
static unsigned short rd16(const unsigned char*p){return p[0]|p[1]<<8;}
static unsigned int rd32(const unsigned char*p){return p[0]|p[1]<<8|p[2]<<16|(unsigned)p[3]<<24;}
static int a_unzip(int argc,char**argv){
 if(argc<2){printf("usage: unzip file.zip [dir]\n");return 1;}
 const char*dir=argc>2?argv[2]:".";mkdir(dir,0755);
 FILE*f=fopen(argv[1],"rb");if(!f){perror(argv[1]);return 1;}
 fseek(f,0,SEEK_END);long size=ftell(f);fseek(f,0,SEEK_SET);
 unsigned char*data=malloc(size);fread(data,1,size,f);fclose(f);
 long pos=0;int count=0;
 while(pos+30<=size&&rd32(data+pos)==0x04034b50){
  unsigned int method=rd16(data+pos+8),csize=rd32(data+pos+18),usize=rd32(data+pos+22);
  unsigned int nlen=rd16(data+pos+26),elen=rd16(data+pos+28);
  char name[1024];memcpy(name,data+pos+30,nlen);name[nlen]=0;
  unsigned char*comp=data+pos+30+nlen+elen;
  char path[2048];snprintf(path,sizeof path,"%s/%s",dir,name);
  if(name[nlen-1]=='/'){mkdir(path,0755);}
  else{
   for(char*p=path+strlen(dir)+1;*p;p++)if(*p=='/'){*p=0;mkdir(path,0755);*p='/';}
   FILE*o=fopen(path,"wb");if(!o){perror(path);return 1;}
   if(method==0)fwrite(comp,1,csize,o);
   else if(method==8){unsigned char*out=malloc(usize);z_stream zs={0};
    zs.next_in=comp;zs.avail_in=csize;zs.next_out=out;zs.avail_out=usize;
    inflateInit2(&zs,-15);inflate(&zs,Z_FINISH);inflateEnd(&zs);
    fwrite(out,1,usize,o);free(out);}
   else{fprintf(stderr,"unzip: method %u unsupported %s\n",method,name);fclose(o);return 1;}
   fclose(o);printf("%s\n",path);count++;
  }
  pos+=30+nlen+elen+csize;
 }
 free(data);printf("unzipped %d files\n",count);return count?0:1;
}
static int a_tar(int argc,char**argv){
 if(argc<3){printf("usage: tar tf|xf file.tar [dir] | tar cf file.tar file...\n");return 1;}
 if(strchr(argv[1],'c')){
  FILE*o=fopen(argv[2],"wb");if(!o){perror(argv[2]);return 1;}
  for(int i=3;i<argc;i++){FILE*f=fopen(argv[i],"rb");if(!f){perror(argv[i]);continue;}
   fseek(f,0,SEEK_END);long sz=ftell(f);fseek(f,0,SEEK_SET);
   unsigned char hdr[512]={0};snprintf((char*)hdr,100,"%s",argv[i]);
   snprintf((char*)hdr+100,8,"0000644");snprintf((char*)hdr+124,12,"%011lo",(unsigned long)sz);
   snprintf((char*)hdr+136,12,"%011lo",(unsigned long)time(NULL));hdr[156]='0';
   memcpy(hdr+257,"ustar",5);memset(hdr+148,' ',8);
   unsigned sum=0;for(int k=0;k<512;k++)sum+=hdr[k];snprintf((char*)hdr+148,8,"%06o",sum);
   fwrite(hdr,1,512,o);char buf[8192];size_t n;long written=0;
   while((n=fread(buf,1,sizeof buf,f))>0){fwrite(buf,1,n,o);written+=n;}
   fclose(f);long pad=(512-written%512)%512;char z[512]={0};fwrite(z,1,pad,o);printf("%s\n",argv[i]);}
  char z[1024]={0};fwrite(z,1,1024,o);fclose(o);return 0;
 }
 const char*dir=argc>3?argv[3]:".";mkdir(dir,0755);
 FILE*f=fopen(argv[2],"rb");if(!f){perror(argv[2]);return 1;}
 unsigned char hdr[512];int count=0;
 while(fread(hdr,1,512,f)==512){
  if(!hdr[0])break;
  char name[101];memcpy(name,hdr,100);name[100]=0;
  long sz=strtol((char*)hdr+124,NULL,8);
  printf("%s %ld\n",name,sz);count++;
  if(strchr(argv[1],'x')){
   char path[2048];snprintf(path,sizeof path,"%s/%s",dir,name);
   for(char*p=path+strlen(dir)+1;*p;p++)if(*p=='/'){*p=0;mkdir(path,0755);*p='/';}
   FILE*o=hdr[156]=='5'?NULL:fopen(path,"wb");
   if(hdr[156]=='5')mkdir(path,0755);
   long left=sz;char buf[8192];
   while(left>0){size_t want=left>8192?8192:left;size_t n=fread(buf,1,want,f);if(o)fwrite(buf,1,n,o);left-=n;}
   if(o)fclose(o);
  }else fseek(f,sz,SEEK_CUR);
  long pad=(512-sz%512)%512;fseek(f,pad,SEEK_CUR);
 }
 fclose(f);return count?0:1;
}
static int a_battery(int argc,char**argv){(void)argc;(void)argv;
 const char*names[]={"hw.model","kern.osrelease","machdep.cpu.brand_string",NULL};
 for(int i=0;names[i];i++){char b[256];size_t l=sizeof b;if(sysctlbyname(names[i],b,&l,NULL,0)==0)printf("%s: %s\n",names[i],b);}
 printf("battery/thermal: see battmgr lines in oslog / adb log\n");return 0;
}
struct applet{const char*name;int(*fn)(int,char**);};
static struct applet applets[]={
 {"screenshot",a_screenshot},{"record",a_record},{"ps",a_ps},{"top",a_top},
 {"hexdump",a_hexdump},{"strings",a_strings},{"sysctl",a_sysctl},{"ping",a_ping},
 {"netstat",a_netstat},{"curl",a_fetch},{"wget",a_fetch},{"fetch",a_fetch},
 {"sqlite3",a_sqlite3},{"plutil",a_plutil},{"defaults",a_defaults},
 {"unzip",a_unzip},{"tar",a_tar},{"battery",a_battery},{"thermal",a_battery},{NULL,NULL}};
int main(int argc,char**argv){
 const char*name=base(argv[0]);
 if(!strcmp(name,"shelltools")){
  if(argc<2){printf("applets:");for(int i=0;applets[i].name;i++)printf(" %s",applets[i].name);printf("\n");return 1;}
  name=argv[1];argc--;argv++;
 }
 for(int i=0;applets[i].name;i++)if(!strcmp(name,applets[i].name))return applets[i].fn(argc,argv);
 fprintf(stderr,"shelltools: unknown %s\n",name);return 1;
}
