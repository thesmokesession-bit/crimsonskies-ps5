/* netlink.c - see netlink.h. C11 + POSIX sockets. Self-contained crypto. */
#define _DEFAULT_SOURCE
#include "netlink.h"
#include "netcompat.h"   /* POSIX or Winsock */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>

/* ---------- SHA-256 (public domain, Brad Conte's reference) ---------- */
typedef struct { uint8_t data[64]; uint32_t datalen; uint64_t bitlen; uint32_t state[8]; } SHA256_CTX;
#define ROR32(a,b) (((a)>>(b))|((a)<<(32-(b))))
static const uint32_t K256[64]={
0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
static void sha256_tf(SHA256_CTX*c,const uint8_t*d){
  uint32_t a,b,e,f,g,h,i,j,t1,t2,m[64],s0,s1,ch,maj;
  for(i=0,j=0;i<16;i++,j+=4) m[i]=(uint32_t)(d[j]<<24)|(uint32_t)(d[j+1]<<16)|(uint32_t)(d[j+2]<<8)|d[j+3];
  for(;i<64;i++){s0=ROR32(m[i-15],7)^ROR32(m[i-15],18)^(m[i-15]>>3);s1=ROR32(m[i-2],17)^ROR32(m[i-2],19)^(m[i-2]>>10);m[i]=m[i-16]+s0+m[i-7]+s1;}
  a=c->state[0];b=c->state[1];e=c->state[2];f=c->state[3];g=c->state[4];h=c->state[5];i=c->state[6];j=c->state[7];
  { uint32_t AA=a,BB=b,CC=e,DD=f,EE=g,FF=h,GG=i,HH=j,t;
    for(t=0;t<64;t++){
      s1=ROR32(EE,6)^ROR32(EE,11)^ROR32(EE,25); ch=(EE&FF)^((~EE)&GG);
      t1=HH+s1+ch+K256[t]+m[t];
      s0=ROR32(AA,2)^ROR32(AA,13)^ROR32(AA,22); maj=(AA&BB)^(AA&CC)^(BB&CC); t2=s0+maj;
      HH=GG;GG=FF;FF=EE;EE=DD+t1;DD=CC;CC=BB;BB=AA;AA=t1+t2;
    }
    c->state[0]+=AA;c->state[1]+=BB;c->state[2]+=CC;c->state[3]+=DD;c->state[4]+=EE;c->state[5]+=FF;c->state[6]+=GG;c->state[7]+=HH;
  }
}
static void sha256_init(SHA256_CTX*c){c->datalen=0;c->bitlen=0;
  c->state[0]=0x6a09e667;c->state[1]=0xbb67ae85;c->state[2]=0x3c6ef372;c->state[3]=0xa54ff53a;
  c->state[4]=0x510e527f;c->state[5]=0x9b05688c;c->state[6]=0x1f83d9ab;c->state[7]=0x5be0cd19;}
static void sha256_update(SHA256_CTX*c,const uint8_t*d,size_t n){
  for(size_t i=0;i<n;i++){c->data[c->datalen++]=d[i]; if(c->datalen==64){sha256_tf(c,c->data);c->bitlen+=512;c->datalen=0;}}}
static void sha256_final(SHA256_CTX*c,uint8_t*h){
  uint32_t i=c->datalen; c->data[i++]=0x80;
  if(c->datalen<56){while(i<56)c->data[i++]=0;} else {while(i<64)c->data[i++]=0; sha256_tf(c,c->data); memset(c->data,0,56);}
  c->bitlen+=(uint64_t)c->datalen*8;
  for(int k=7;k>=0;k--) c->data[56+ (7-k)]=(uint8_t)(c->bitlen>>(k*8));
  sha256_tf(c,c->data);
  for(i=0;i<8;i++){h[i*4]=(uint8_t)(c->state[i]>>24);h[i*4+1]=(uint8_t)(c->state[i]>>16);h[i*4+2]=(uint8_t)(c->state[i]>>8);h[i*4+3]=(uint8_t)c->state[i];}}
static void sha256(const uint8_t*d,size_t n,uint8_t out[32]){SHA256_CTX c;sha256_init(&c);sha256_update(&c,d,n);sha256_final(&c,out);}
void nl_hmac_sha256(const uint8_t*key,size_t klen,const uint8_t*msg,size_t mlen,uint8_t out[32]){
  uint8_t k[64],ki[64],ko[64],ih[32]; size_t i;
  memset(k,0,64);
  if(klen>64) sha256(key,klen,k); else memcpy(k,key,klen);
  for(i=0;i<64;i++){ki[i]=k[i]^0x36; ko[i]=k[i]^0x5c;}
  SHA256_CTX c; sha256_init(&c); sha256_update(&c,ki,64); sha256_update(&c,msg,mlen); sha256_final(&c,ih);
  sha256_init(&c); sha256_update(&c,ko,64); sha256_update(&c,ih,32); sha256_final(&c,out);
}

/* ---------- packet + link ---------- */
#define NL_MAGIC0 'C'
#define NL_HELLO 1
#define NL_DATA  2
#define NL_HDR   32
#define NL_MAC   16
#define NL_MAXPKT 1200
#define NL_SALT  "CSKY-syslink-v1"
#define NL_MAXPEERS 16

struct NetLink {
  int fd;
  uint8_t key[32];       /* session key = HMAC(SALT, room_code) */
  uint32_t self_id;
  uint16_t port;         /* derived game port */
  uint16_t bound;        /* port actually bound */
  NetPeer peers[NL_MAXPEERS];
  int npeers;
};

static void derive(const char*code, uint8_t key[32], uint16_t*port){
  nl_hmac_sha256((const uint8_t*)NL_SALT,sizeof(NL_SALT)-1,(const uint8_t*)code,strlen(code),key);
  uint16_t p=(uint16_t)(((key[0]<<8)|key[1]));
  *port=(uint16_t)(20000 + (p % 40000));
}
uint16_t netlink_port_for(const char*code){uint8_t k[32];uint16_t p;derive(code,k,&p);return p;}

/* MAC over the packet with the mac field (offset 16..31) treated as zero. */
static void pkt_mac(const uint8_t*key,const uint8_t*pkt,size_t len,uint8_t mac[32]){
  uint8_t tmp[NL_MAXPKT]; memcpy(tmp,pkt,len); memset(tmp+16,0,NL_MAC);
  nl_hmac_sha256(key,32,tmp,len,mac);
}
static int ct_eq(const uint8_t*a,const uint8_t*b,size_t n){uint8_t d=0;for(size_t i=0;i<n;i++)d=(uint8_t)(d|(a[i]^b[i]));return d==0;}

static size_t build(const NetLink*nl,uint8_t type,const void*pl,size_t len,uint8_t*out,size_t cap){
  if(len>(size_t)(NL_MAXPKT-NL_HDR) || cap<(size_t)NL_HDR+len) return 0;
  memset(out,0,NL_HDR);
  out[0]='C';out[1]='S';out[2]='K';out[3]='Y'; out[4]=type;
  out[8]=(uint8_t)nl->self_id;out[9]=(uint8_t)(nl->self_id>>8);out[10]=(uint8_t)(nl->self_id>>16);out[11]=(uint8_t)(nl->self_id>>24);
  out[12]=(uint8_t)len; out[13]=(uint8_t)(len>>8);
  if(len) memcpy(out+NL_HDR,pl,len);
  uint8_t mac[32]; pkt_mac(nl->key,out,NL_HDR+len,mac); memcpy(out+16,mac,NL_MAC);
  return NL_HDR+len;
}
size_t netlink_build_test_packet(NetLink*nl,uint8_t type,const void*pl,size_t len,uint8_t*out,size_t cap){return build(nl,type,pl,len,out,cap);}

int netlink_send_raw(NetLink*nl,const char*ip,uint16_t port,const uint8_t*pkt,size_t len){
  struct sockaddr_in d; memset(&d,0,sizeof d); d.sin_family=AF_INET; d.sin_port=htons(port);
  if(inet_pton(AF_INET,ip,&d.sin_addr)!=1) return -1;
  return (int)sendto(nl->fd,(const char*)pkt,(int)len,0,(struct sockaddr*)&d,sizeof d);
}

NetLink *netlink_open(const char*code,const char*bind_ip,uint16_t bind_port){
  NetLink*nl=calloc(1,sizeof*nl); if(!nl) return NULL;
  derive(code,nl->key,&nl->port);
  if(bind_port==0) bind_port=nl->port;
  nc_init(); nc_random(&nl->self_id,sizeof nl->self_id);
  nl->fd=(int)socket(AF_INET,SOCK_DGRAM,0); if(nl->fd<0){free(nl);return NULL;}
  /* No SO_REUSEADDR: on Linux it lets two UDP sockets share a port (the second
   * steals unicast). A taken port must fail so a second instance moves on. */
  int on=1; setsockopt(nl->fd,SOL_SOCKET,SO_BROADCAST,(const char*)&on,sizeof on);
  struct sockaddr_in a; memset(&a,0,sizeof a); a.sin_family=AF_INET; a.sin_port=htons(bind_port);
  if(inet_pton(AF_INET,bind_ip,&a.sin_addr)!=1){nc_close(nl->fd);free(nl);return NULL;}
  if(bind(nl->fd,(struct sockaddr*)&a,sizeof a)<0){nc_close(nl->fd);free(nl);return NULL;}
  nc_nonblock(nl->fd);
  socklen_t al=sizeof a; if(getsockname(nl->fd,(struct sockaddr*)&a,&al)==0) nl->bound=ntohs(a.sin_port);
  return nl;
}

static int peer_known(NetLink*nl,uint32_t ip_be,uint16_t port_be,uint32_t id){
  for(int i=0;i<nl->npeers;i++) if(nl->peers[i].ip_be==ip_be&&nl->peers[i].port_be==port_be&&nl->peers[i].id==id) return 1;
  return 0;
}
static void peer_add(NetLink*nl,uint32_t ip_be,uint16_t port_be,uint32_t id){
  if(id==nl->self_id||peer_known(nl,ip_be,port_be,id)) return;
  /* A peer heard on loopback is on this machine: loopback always delivers, its LAN address
   * may not (sl13: 87% failed sends). Senders take the first entry per id, so loopback
   * takes the earlier slot and the other address moves to the new one. */
  if(ip_be==htonl(INADDR_LOOPBACK)) for(int i=0;i<nl->npeers;i++) if(nl->peers[i].id==id){
    uint32_t ti=nl->peers[i].ip_be; uint16_t tp=nl->peers[i].port_be;
    nl->peers[i].ip_be=ip_be; nl->peers[i].port_be=port_be; ip_be=ti; port_be=tp; break; }
  if(nl->npeers>=NL_MAXPEERS) return;
  nl->peers[nl->npeers].ip_be=ip_be; nl->peers[nl->npeers].port_be=port_be; nl->peers[nl->npeers].id=id; nl->npeers++;
}

int netlink_announce(NetLink*nl,const char*dip,uint16_t dport){
  if(dport==0) dport=nl->port;
  uint8_t pkt[NL_HDR]; size_t n=build(nl,NL_HELLO,NULL,0,pkt,sizeof pkt);
  return netlink_send_raw(nl,dip,dport,pkt,n);
}
int netlink_broadcast(NetLink*nl,const void*buf,size_t len){
  uint8_t pkt[NL_MAXPKT]; size_t n=build(nl,NL_DATA,buf,len,pkt,sizeof pkt); if(!n) return -1;
  int sent=0;
  for(int i=0;i<nl->npeers;i++){
    struct sockaddr_in d; memset(&d,0,sizeof d); d.sin_family=AF_INET; d.sin_addr.s_addr=nl->peers[i].ip_be; d.sin_port=nl->peers[i].port_be;
    if(sendto(nl->fd,(const char*)pkt,(int)n,0,(struct sockaddr*)&d,sizeof d)>0) sent++;
  }
  return sent;
}
int netlink_poll(NetLink*nl,void*buf,size_t buflen,NetPeer*from){
  uint8_t pkt[NL_MAXPKT]; int got=-1;
  for(;;){
    struct sockaddr_in s; socklen_t sl=sizeof s;
    nc_ssize n=recvfrom(nl->fd,(char*)pkt,sizeof pkt,0,(struct sockaddr*)&s,&sl);
    if(n<0) break;                                        /* would block (or error): done */
    if(n<NL_HDR) continue;
    if(pkt[0]!='C'||pkt[1]!='S'||pkt[2]!='K'||pkt[3]!='Y') continue;
    uint16_t plen=(uint16_t)(pkt[12]|(pkt[13]<<8));
    if((size_t)n!=(size_t)NL_HDR+plen) continue;
    uint8_t mac[32]; pkt_mac(nl->key,pkt,(size_t)n,mac);
    if(!ct_eq(mac,pkt+16,NL_MAC)) continue;              /* wrong code or forged: drop */
    uint32_t id=(uint32_t)pkt[8]|((uint32_t)pkt[9]<<8)|((uint32_t)pkt[10]<<16)|((uint32_t)pkt[11]<<24);
    if(id==nl->self_id) continue;                         /* ignore our own */
    peer_add(nl,s.sin_addr.s_addr,s.sin_port,id);
    if(pkt[4]==NL_DATA && got<0){
      size_t cp=plen<buflen?plen:buflen; if(buf&&cp) memcpy(buf,pkt+NL_HDR,cp);
      if(from){from->ip_be=s.sin_addr.s_addr;from->port_be=s.sin_port;from->id=id;}
      got=(int)plen;
      break;                                              /* one DATA per call: never drop the next */
    }
  }
  return got;
}
int netlink_peer_count(const NetLink*nl){return nl->npeers;}
uint32_t netlink_self_id(const NetLink*nl){return nl->self_id;}
void netlink_set_id(NetLink*nl,uint32_t id){nl->self_id=id;}
void netlink_close(NetLink*nl){if(nl){if(nl->fd>=0)nc_close(nl->fd);free(nl);}}
int netlink_fd(const NetLink*nl){return nl->fd;}
uint16_t netlink_bound_port(const NetLink*nl){return nl->bound;}
const NetPeer *netlink_peers(const NetLink*nl,int*n){*n=nl->npeers;return nl->peers;}
int netlink_send_to(NetLink*nl,const NetPeer*p,const void*buf,size_t len){
  uint8_t pkt[NL_MAXPKT]; size_t n=build(nl,NL_DATA,buf,len,pkt,sizeof pkt); if(!n) return -1;
  struct sockaddr_in d; memset(&d,0,sizeof d); d.sin_family=AF_INET; d.sin_addr.s_addr=p->ip_be; d.sin_port=p->port_be;
  int r=-1;   /* a full send buffer (ENOBUFS on macOS/BSD, EAGAIN) is momentary: retry twice, 1 ms apart */
  for(int t=0;t<3;t++){ r=(int)sendto(nl->fd,(const char*)pkt,(int)n,0,(struct sockaddr*)&d,sizeof d);
    if(r>=0||!(nc_wouldblock()||errno==ENOBUFS)) break;
    nc_sleep_ms(1);
  }
  return r;
}

#ifdef NET_SELFTEST
#include <assert.h>
#define usleep(us) nc_sleep_ms((us)/1000)
static void pump(NetLink*a,NetLink*b){
  uint8_t buf[256]; NetPeer f;
  for(int i=0;i<5;i++){ netlink_poll(a,buf,sizeof buf,&f); netlink_poll(b,buf,sizeof buf,&f); usleep(2000); }
}
int main(void){
  /* SHA-256 known-answer: "abc" -> ba7816bf... proves the hash is standard,
     so the HMAC interoperates and the wrong-code rejection rests on real crypto. */
  { uint8_t h[32]; sha256((const uint8_t*)"abc",3,h);
    static const uint8_t want[32]={0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,
      0x5d,0xae,0x22,0x23,0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad};
    assert(!memcmp(h,want,32)); }
  const char*code="otter-lamp-rowboat";
  NetLink*A=netlink_open(code,"127.0.0.1",41001);
  NetLink*B=netlink_open(code,"127.0.0.1",41002);
  assert(A&&B);
  /* port derivation is deterministic and in range */
  assert(netlink_port_for(code)==netlink_port_for(code));
  assert(netlink_port_for(code)>=20000);
  /* discover */
  assert(netlink_announce(A,"127.0.0.1",41002)>0);
  assert(netlink_announce(B,"127.0.0.1",41001)>0);
  pump(A,B);
  assert(netlink_peer_count(A)==1 && netlink_peer_count(B)==1);
  /* signed DATA A->B delivered */
  uint8_t buf[256]; NetPeer f; memset(&f,0,sizeof f);
  assert(netlink_broadcast(A,"ping",4)==1);
  int got=-1; for(int i=0;i<6&&got<0;i++){got=netlink_poll(B,buf,sizeof buf,&f); usleep(2000);}
  assert(got==4 && !memcmp(buf,"ping",4) && f.id==netlink_self_id(A));
  /* wrong room code never links */
  NetLink*C=netlink_open("WRONG-code","127.0.0.1",41003);
  assert(C);
  assert(netlink_announce(C,"127.0.0.1",41002)>0);
  for(int i=0;i<6;i++){netlink_poll(B,buf,sizeof buf,&f); usleep(2000);}
  assert(netlink_peer_count(B)==1);            /* C rejected: only A known */
  /* same peer heard on its LAN address, then on loopback: loopback takes the first slot */
  { NetLink*P=netlink_open(code,"127.0.0.1",41009); assert(P);
    uint32_t lan=inet_addr("10.0.0.34"), lo=htonl(INADDR_LOOPBACK);
    peer_add(P,lan,htons(28945),0x1234); peer_add(P,inet_addr("10.0.0.35"),htons(28944),0x5678);
    peer_add(P,lo,htons(28945),0x1234); peer_add(P,lo,htons(28945),0x1234);
    int n; const NetPeer*q=netlink_peers(P,&n);
    assert(n==3 && q[0].ip_be==lo && q[0].id==0x1234 && q[1].id==0x5678 && q[2].ip_be==lan && q[2].id==0x1234);
    netlink_close(P); }
  /* forged packet (valid build, flipped MAC byte) is dropped */
  uint8_t fake[64]; size_t fn=netlink_build_test_packet(A,NL_DATA,"evil",4,fake,sizeof fake);
  assert(fn>0); fake[16]^=0x01;                /* corrupt the MAC */
  assert(netlink_send_raw(A,"127.0.0.1",41002,fake,fn)>0);
  int got2=-2; for(int i=0;i<6;i++){got2=netlink_poll(B,buf,sizeof buf,&f); usleep(2000); if(got2>=0) break;}
  assert(got2<0);                              /* nothing delivered from the forgery */
  netlink_close(A);netlink_close(B);netlink_close(C);
  printf("NETLINK_SELFTEST_OK\n");
  return 0;
}
#endif
