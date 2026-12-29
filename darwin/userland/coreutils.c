/* Multicall coreutils for SSH shell on chenfeng iOS: /darwin/bin/{ls,cat,...} -> coreutils */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/statvfs.h>
#include <sys/mount.h>
#include <sys/utsname.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <pwd.h>
#include <grp.h>
#include <signal.h>
#include <ctype.h>
#include <limits.h>
extern char **environ;
static const char *prog;
static int err(const char *what){fprintf(stderr,"%s: %s: %s\n",prog,what,strerror(errno));return 1;}
static int copyfile(const char *src,const char *dst){
 int in=open(src,O_RDONLY); if(in<0)return err(src);
 struct stat st; if(fstat(in,&st)<0){close(in);return err(src);}
 int out=open(dst,O_WRONLY|O_CREAT|O_TRUNC,0777); if(out<0){close(in);return err(dst);}
 char buf[65536]; ssize_t n; int rc=0;
 while((n=read(in,buf,sizeof buf))>0){ssize_t off=0;while(off<n){ssize_t w=write(out,buf+off,n-off);if(w<0){rc=err(dst);goto done;}off+=w;}}
 if(n<0)rc=err(src);
 fchmod(out,st.st_mode&07777);
 done: close(in); if(close(out)<0&&!rc)rc=err(dst); return rc;
}
static int isdir(const char *p){struct stat st;return stat(p,&st)==0&&S_ISDIR(st.st_mode);}
static char *joinpath(const char *a,const char *b){char *r;asprintf(&r,"%s/%s",a,b);return r;}
static const char *base(const char *p){const char *s=strrchr(p,'/');return s?s+1:p;}

static int a_ls(int argc,char **argv){
 int lng=0,all=0,rc=0; int i=1;
 for(;i<argc&&argv[i][0]=='-'&&argv[i][1];i++){for(char *p=argv[i]+1;*p;p++){if(*p=='l')lng=1;else if(*p=='a')all=1;else if(*p=='h'){}else{fprintf(stderr,"ls: -%c unknown\n",*p);return 1;}}}
 if(i>=argc){argv[--i]=".";argc=i+1;}
 for(;i<argc;i++){
  struct stat st; if(stat(argv[i],&st)<0){rc=err(argv[i]);continue;}
  if(!S_ISDIR(st.st_mode)){printf("%s\n",argv[i]);continue;}
  DIR *d=opendir(argv[i]); if(!d){rc=err(argv[i]);continue;}
  struct dirent *e;
  while((e=readdir(d))){
   if(!all&&e->d_name[0]=='.')continue;
   if(lng){char *p=joinpath(argv[i],e->d_name);struct stat s;if(lstat(p,&s)==0){
     char mode[11]="----------"; mode[0]=S_ISDIR(s.st_mode)?'d':S_ISLNK(s.st_mode)?'l':'-';
     const char *rwx="rwxrwxrwx"; for(int k=0;k<9;k++) if(s.st_mode&(0400>>k)) mode[1+k]=rwx[k];
     char tb[64]; struct tm tmv; localtime_r(&s.st_mtime,&tmv); strftime(tb,sizeof tb,"%Y-%m-%d %H:%M",&tmv);
     printf("%s %4d %6d %6d %10lld %s %s",mode,(int)s.st_nlink,(int)s.st_uid,(int)s.st_gid,(long long)s.st_size,tb,e->d_name);
     if(S_ISLNK(s.st_mode)){char tgt[PATH_MAX];ssize_t n=readlink(p,tgt,sizeof tgt-1);if(n>0){tgt[n]=0;printf(" -> %s",tgt);}}
     printf("\n");
   } free(p);} else printf("%s\n",e->d_name);
  }
  closedir(d);
 }
 return rc;
}
static int a_cat(int argc,char **argv){
 if(argc<2){char buf[65536];ssize_t n;while((n=read(0,buf,sizeof buf))>0)write(1,buf,n);return 0;}
 int rc=0; for(int i=1;i<argc;i++){if(!strcmp(argv[i],"-")){char buf[65536];ssize_t n;while((n=read(0,buf,sizeof buf))>0)write(1,buf,n);continue;}
  int fd=open(argv[i],O_RDONLY); if(fd<0){rc=err(argv[i]);continue;}
  char buf[65536];ssize_t n;while((n=read(fd,buf,sizeof buf))>0){ssize_t off=0;while(off<n){ssize_t w=write(1,buf+off,n-off);if(w<0){rc=err("stdout");break;}off+=w;}}
  close(fd);} return rc;
}
static int a_cp(int argc,char **argv){
 int rec=0,i=1; for(;i<argc&&argv[i][0]=='-'&&argv[i][1];i++)for(char*p=argv[i]+1;*p;p++)if(*p=='r'||*p=='R'||*p=='a')rec=1;
 if(argc-i<2){fprintf(stderr,"usage: cp [-r] src... dst\n");return 1;}
 const char *dst=argv[argc-1]; int rc=0;
 for(int j=i;j<argc-1;j++){
  char *target=isdir(dst)?joinpath(dst,base(argv[j])):strdup(dst);
  if(isdir(argv[j])){
   if(!rec){fprintf(stderr,"cp: %s is a directory (use -r)\n",argv[j]);rc=1;free(target);continue;}
   mkdir(target,0777); DIR *d=opendir(argv[j]); struct dirent *e;
   while(d&&(e=readdir(d))){if(!strcmp(e->d_name,".")||!strcmp(e->d_name,".."))continue;
     char *s=joinpath(argv[j],e->d_name),*t=joinpath(target,e->d_name);
     char *sub[]={"cp","-r",s,t}; if(a_cp(4,sub))rc=1; free(s);free(t);}
   if(d)closedir(d);
  } else if(copyfile(argv[j],target))rc=1;
  free(target);
 } return rc;
}
static int a_mv(int argc,char **argv){
 if(argc<3){fprintf(stderr,"usage: mv src... dst\n");return 1;}
 const char *dst=argv[argc-1];int rc=0;
 for(int i=1;i<argc-1;i++){char *t=isdir(dst)?joinpath(dst,base(argv[i])):strdup(dst);
  if(rename(argv[i],t)<0){if(errno==EXDEV){char *sub[]={"cp","-r",argv[i],t};if(a_cp(4,sub)||remove(argv[i])<0)rc=err(argv[i]);}else rc=err(argv[i]);}
  free(t);} return rc;
}
static int rmrec(const char *p){
 struct stat st; if(lstat(p,&st)<0)return err(p);
 if(S_ISDIR(st.st_mode)){DIR*d=opendir(p);struct dirent*e;int rc=0;
  while(d&&(e=readdir(d))){if(!strcmp(e->d_name,".")||!strcmp(e->d_name,".."))continue;char*c=joinpath(p,e->d_name);if(rmrec(c))rc=1;free(c);}
  if(d)closedir(d); if(rmdir(p)<0)rc=err(p); return rc;}
 return remove(p)<0?err(p):0;
}
static int a_rm(int argc,char **argv){
 int rec=0,force=0,i=1;for(;i<argc&&argv[i][0]=='-'&&argv[i][1];i++)for(char*p=argv[i]+1;*p;p++){if(*p=='r'||*p=='R')rec=1;if(*p=='f')force=1;}
 int rc=0;for(;i<argc;i++){struct stat st;if(lstat(argv[i],&st)<0){if(!force)rc=err(argv[i]);continue;}
  if(S_ISDIR(st.st_mode)&&!rec){fprintf(stderr,"rm: %s is a directory (use -r)\n",argv[i]);rc=1;continue;}
  if(rmrec(argv[i])&&!force)rc=1;}return rc;
}
static int a_mkdir(int argc,char **argv){
 int parents=0,i=1;for(;i<argc&&argv[i][0]=='-'&&argv[i][1];i++)for(char*p=argv[i]+1;*p;p++)if(*p=='p')parents=1;
 int rc=0;for(;i<argc;i++){
  if(parents){char *tmp=strdup(argv[i]);for(char*p=tmp+1;*p;p++)if(*p=='/'){*p=0;mkdir(tmp,0777);*p='/';}free(tmp);}
  if(mkdir(argv[i],0777)<0&&errno!=EEXIST)rc=err(argv[i]);}return rc;
}
static int a_rmdir(int argc,char **argv){int rc=0;for(int i=1;i<argc;i++)if(rmdir(argv[i])<0)rc=err(argv[i]);return rc;}
static int a_touch(int argc,char **argv){int rc=0;for(int i=1;i<argc;i++){int fd=open(argv[i],O_WRONLY|O_CREAT,0666);if(fd<0)rc=err(argv[i]);else{close(fd);utimensat(AT_FDCWD,argv[i],NULL,0);}}return rc;}
static int a_id(int argc,char **argv){(void)argc;(void)argv;
 uid_t u=getuid();struct passwd*pw=getpwuid(u);
 printf("uid=%d(%s) gid=%d",u,pw?pw->pw_name:"?",getgid());
 struct group*gr=getgrgid(getgid()); if(gr)printf("(%s)",gr->gr_name);
 printf(" euid=%d egid=%d\n",geteuid(),getegid());return 0;}
static int a_pwd(int argc,char **argv){(void)argc;(void)argv;char b[PATH_MAX];if(!getcwd(b,sizeof b))return err("pwd");printf("%s\n",b);return 0;}
static int a_env(int argc,char **argv){
 int i=1; while(i<argc&&strchr(argv[i],'=')&&argv[i][0]!='-'){putenv(argv[i]);i++;}
 if(i<argc){execvp(argv[i],argv+i);return err(argv[i]);}
 for(char **e=environ;*e;e++)printf("%s\n",*e);return 0;}
static int a_headtail(int argc,char **argv,int tail){
 long n=10;int i=1;
 for(;i<argc&&argv[i][0]=='-'&&argv[i][1];i++){if(argv[i][1]=='n'&&argv[i][2])n=atol(argv[i]+2);else if(argv[i][1]=='n'&&i+1<argc)n=atol(argv[++i]);else if(isdigit((unsigned char)argv[i][1]))n=atol(argv[i]+1);}
 FILE *f=stdin; if(i<argc){f=fopen(argv[i],"r");if(!f)return err(argv[i]);}
 char *line=NULL;size_t cap=0;ssize_t len;
 if(!tail){long c=0;while(c<n&&(len=getline(&line,&cap,f))>0){fwrite(line,1,len,stdout);c++;}}
 else{char **ring=calloc(n>0?n:1,sizeof(char*));long c=0;
  while((len=getline(&line,&cap,f))>0){if(n>0){free(ring[c%n]);ring[c%n]=strdup(line);}c++;}
  long start=c>n?c-n:0;for(long k=start;k<c;k++)fputs(ring[k%n],stdout);}
 free(line); if(f!=stdin)fclose(f);return 0;}
static int a_grep(int argc,char **argv){
 int inv=0,icase=0,line_no=0,count_only=0,i=1;
 for(;i<argc&&argv[i][0]=='-'&&argv[i][1];i++)for(char*p=argv[i]+1;*p;p++){if(*p=='v')inv=1;else if(*p=='i')icase=1;else if(*p=='n')line_no=1;else if(*p=='c')count_only=1;else if(*p=='r'||*p=='R'){}else{fprintf(stderr,"grep: -%c unknown\n",*p);return 2;}}
 if(i>=argc){fprintf(stderr,"usage: grep [-vin c] pattern [file...]\n");return 2;}
 const char *pat=argv[i++]; int any=0;
 int nfiles=argc-i;
 for(int fi=0;fi<(nfiles?nfiles:1);fi++){
  FILE *f=stdin; const char *name=NULL;
  if(nfiles){name=argv[i+fi];f=fopen(name,"r");if(!f){err(name);continue;}}
  char *line=NULL;size_t cap=0;long ln=0,cnt=0;
  while(getline(&line,&cap,f)>0){ln++;
   int m=icase?(strcasestr(line,pat)!=NULL):(strstr(line,pat)!=NULL);
   if(inv)m=!m;
   if(m){any=1;cnt++;if(!count_only){if(nfiles>1)printf("%s:",name);if(line_no)printf("%ld:",ln);fputs(line,stdout);if(line[strlen(line)-1]!='\n')printf("\n");}}}
  if(count_only){if(nfiles>1)printf("%s:",name);printf("%ld\n",cnt);}
  free(line);if(f!=stdin)fclose(f);}
 return any?0:1;
}
static int a_wc(int argc,char **argv){
 int i=1;for(;i<argc&&argv[i][0]=='-'&&argv[i][1];i++){}
 int nfiles=argc-i,rc=0;
 for(int fi=0;fi<(nfiles?nfiles:1);fi++){
  FILE*f=stdin;const char*name=NULL;
  if(nfiles){name=argv[i+fi];f=fopen(name,"r");if(!f){rc=err(name);continue;}}
  long lines=0,words=0,bytes=0;int c,inw=0;
  while((c=fgetc(f))!=EOF){bytes++;if(c=='\n')lines++;if(isspace(c))inw=0;else if(!inw){words++;inw=1;}}
  printf("%ld %ld %ld",lines,words,bytes);if(name)printf(" %s",name);printf("\n");
  if(f!=stdin)fclose(f);}return rc;
}
static int a_chmod(int argc,char **argv){
 if(argc<3){fprintf(stderr,"usage: chmod MODE file...\n");return 1;}
 mode_t m=strtoul(argv[1],NULL,8);int rc=0;
 for(int i=2;i<argc;i++)if(chmod(argv[i],m)<0)rc=err(argv[i]);return rc;}
static int a_ln(int argc,char **argv){
 int sym=0,force=0,i=1;for(;i<argc&&argv[i][0]=='-'&&argv[i][1];i++)for(char*p=argv[i]+1;*p;p++){if(*p=='s')sym=1;if(*p=='f')force=1;}
 if(argc-i<2){fprintf(stderr,"usage: ln [-sf] target link\n");return 1;}
 const char *target=argv[i],*linkp=argv[i+1];
 char *t=isdir(linkp)?joinpath(linkp,base(target)):strdup(linkp);
 if(force)remove(t);
 int rc=(sym?symlink(target,t):link(target,t))<0?err(t):0;free(t);return rc;}
static int a_stat(int argc,char **argv){int rc=0;
 for(int i=1;i<argc;i++){struct stat st;if(lstat(argv[i],&st)<0){rc=err(argv[i]);continue;}
  printf("%s: size=%lld mode=%o uid=%d gid=%d inode=%llu links=%d mtime=%lld\n",argv[i],(long long)st.st_size,st.st_mode&07777,st.st_uid,st.st_gid,(unsigned long long)st.st_ino,(int)st.st_nlink,(long long)st.st_mtime);}return rc;}
static int a_df(int argc,char **argv){
 const char *paths[16];int n=0;
 for(int i=1;i<argc&&n<16;i++)if(argv[i][0]!='-')paths[n++]=argv[i];
 if(!n)paths[n++]="/";
 printf("%-24s %12s %12s %12s %s\n","Filesystem","1K-blocks","Used","Available","Mounted on");
 for(int i=0;i<n;i++){struct statvfs v;if(statvfs(paths[i],&v)<0){err(paths[i]);continue;}
  unsigned long long total=(unsigned long long)v.f_blocks*v.f_frsize/1024;
  unsigned long long avail=(unsigned long long)v.f_bavail*v.f_frsize/1024;
  unsigned long long used=total-(unsigned long long)v.f_bfree*v.f_frsize/1024;
  printf("%-24s %12llu %12llu %12llu %s\n",paths[i],total,used,avail,paths[i]);}return 0;}
static int a_mount(int argc,char **argv){(void)argc;(void)argv;
 int n=getfsstat(NULL,0,MNT_NOWAIT); if(n<=0)return err("mount");
 struct statfs *fs=malloc(sizeof(struct statfs)*n); n=getfsstat(fs,sizeof(struct statfs)*n,MNT_NOWAIT);
 for(int i=0;i<n;i++)printf("%s on %s (%s)\n",fs[i].f_mntfromname,fs[i].f_mntonname,fs[i].f_fstypename);
 free(fs);return 0;}
static int a_killall(int argc,char **argv){
 int sig=SIGTERM,i=1;
 for(;i<argc&&argv[i][0]=='-'&&argv[i][1];i++){if(isdigit((unsigned char)argv[i][1]))sig=atoi(argv[i]+1);else if(!strcmp(argv[i],"-9"))sig=9;else if(!strcmp(argv[i],"-TERM"))sig=SIGTERM;else if(!strcmp(argv[i],"-KILL"))sig=SIGKILL;}
 if(i>=argc){fprintf(stderr,"usage: killall [-9] name...\n");return 1;}
 /* iOS: no /proc; use sysctl via libproc-free approach: iterate pids with proc_listpids if available */
 extern int proc_listpids(int,unsigned int,void*,int);
 extern int proc_name(int,void*,unsigned int);
 int bytes=proc_listpids(1,0,NULL,0); if(bytes<=0)return err("proc_listpids");
 int *pids=malloc(bytes); bytes=proc_listpids(1,0,pids,bytes); int count=bytes/sizeof(int),found=0;
 for(int j=i;j<argc;j++)for(int k=0;k<count;k++){char name[256];if(proc_name(pids[k],name,sizeof name)>0&&!strcmp(name,argv[j])){if(kill(pids[k],sig)==0)found++;}}
 free(pids); if(!found){fprintf(stderr,"killall: no process found\n");return 1;} return 0;}
static int a_sleep(int argc,char **argv){if(argc<2)return 1;double s=atof(argv[1]);usleep((useconds_t)(s*1000000));return 0;}
static int a_date(int argc,char **argv){(void)argc;(void)argv;time_t t=time(NULL);char b[128];struct tm tmv;localtime_r(&t,&tmv);strftime(b,sizeof b,"%a %b %e %H:%M:%S %Z %Y",&tmv);printf("%s\n",b);return 0;}
static int a_uname(int argc,char **argv){
 struct utsname u;uname(&u);int all=0;for(int i=1;i<argc;i++)if(strchr(argv[i],'a'))all=1;
 if(all)printf("%s %s %s %s %s\n",u.sysname,u.nodename,u.release,u.version,u.machine);
 else printf("%s\n",u.sysname);return 0;}
static int a_echo(int argc,char **argv){for(int i=1;i<argc;i++)printf("%s%s",i>1?" ":"",argv[i]);printf("\n");return 0;}
static int a_true(int argc,char **argv){(void)argc;(void)argv;return 0;}
static int a_false(int argc,char **argv){(void)argc;(void)argv;return 1;}
static int a_which(int argc,char **argv){int rc=0;
 const char *path=getenv("PATH");if(!path)path="/darwin/bin:/usr/bin:/bin";
 for(int i=1;i<argc;i++){int found=0;char *copy=strdup(path),*save=NULL;
  for(char *dir=strtok_r(copy,":",&save);dir;dir=strtok_r(NULL,":",&save)){char*p=joinpath(dir,argv[i]);if(access(p,X_OK)==0){printf("%s\n",p);found=1;free(p);break;}free(p);}
  free(copy);if(!found)rc=1;}return rc;}

struct applet{const char *name;int (*fn)(int,char**);};
static struct applet applets[]={
 {"ls",a_ls},{"cat",a_cat},{"cp",a_cp},{"mv",a_mv},{"rm",a_rm},{"mkdir",a_mkdir},{"rmdir",a_rmdir},
 {"touch",a_touch},{"id",a_id},{"pwd",a_pwd},{"env",a_env},{"printenv",a_env},
 {"grep",a_grep},{"wc",a_wc},{"chmod",a_chmod},{"ln",a_ln},{"stat",a_stat},{"df",a_df},
 {"mount",a_mount},{"killall",a_killall},{"sleep",a_sleep},{"date",a_date},{"uname",a_uname},
 {"echo",a_echo},{"true",a_true},{"false",a_false},{"which",a_which},{NULL,NULL}};
int main(int argc,char **argv){
 const char *name=base(argv[0]); prog=name;
 if(!strcmp(name,"coreutils")){
  if(argc<2){printf("usage: coreutils applet [args]\napplets:");for(int i=0;applets[i].name;i++)printf(" %s",applets[i].name);printf(" head tail\n");return 1;}
  name=argv[1]; prog=name; argc--; argv++;
 }
 if(!strcmp(name,"head"))return a_headtail(argc,argv,0);
 if(!strcmp(name,"tail"))return a_headtail(argc,argv,1);
 for(int i=0;applets[i].name;i++)if(!strcmp(name,applets[i].name))return applets[i].fn(argc,argv);
 fprintf(stderr,"coreutils: unknown applet %s\n",name);return 1;
}
