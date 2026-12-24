// bwsim: execution-driven Broadway (750CL) cache model. Runs a Dolphin snapshot (snap.py) of the real binary in a PPC
// interpreter and feeds every fetch / load / store to L1I, L1D (32K/8w/32B, PLRU), L2 (256K/2w/64B tags, 2 sectors, LRU).
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>
#include <map>
#include <unordered_map>
#include <algorithm>
#include <functional>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef int8_t s8; typedef int16_t s16; typedef int32_t s32; typedef int64_t s64;
#define L(x) __builtin_expect(!!(x),1)
#define U(x) __builtin_expect(!!(x),0)
static u8 *M1, *M2, *LC;
static double optd(const char*n,double d){const char*e=getenv(n);return e?atof(e):d;}
static u32 opth(const char*n,u32 d){const char*e=getenv(n);return e?strtoul(e,0,16):d;}
// ---------------- CPU state
static u32 r[32], pc, npc, msr, cr, lr, ctr, spr[1024], xerCA, xerSO, xerOV, xerBC; static double f0[32], f1[32]; static u64 fscr;
static u64 tb0; static double cyc; static u64 icnt, instrLimit; static u32 resv; static bool resvOn;
static double decAt=1e300;
// ---------------- stats
enum{NZ=64}; static u32 zoneAddr; static int Z;
struct ZS{ u64 n,l1i,l2i,l1d,l1dl,l2d,l2dl,mis,br; double ist,dst,cy; u64 l2dl1,l2dl2; }; static ZS zs[NZ], zs0[NZ];
static u32 armLo,armHi,arm7Lo,arm7Hi;
struct PS{ u32 l1i,l2i,l1d,l2d,ex; double st; }; static std::unordered_map<u32,PS> pcD, lnI;   // D by pc, I by line va
static bool wantPc;
// ---------------- caches
struct L1{ u32 tag[128][8]; u8 val[128],dirty[128],plru[128]; double rdy[128][8];
 int find(u32 l){ u32 s=l&127,t=l>>7; for(int w=0;w<8;w++) if(((val[s]>>w)&1)&&tag[s][w]==t) return w; return -1; }
 void touch(u32 s,int w){ u8&p=plru[s]; // tree bits: b0 root, b1/b2, b3..b6 ; bit=1 -> victim on the right
   if(w<4){p|=1; if(w<2){p|=2; if(w==0)p|=8; else p&=~8;} else {p&=~2; if(w==2)p|=16; else p&=~16;}}
   else {p&=~1; if(w<6){p|=4; if(w==4)p|=32; else p&=~32;} else {p&=~4; if(w==6)p|=64; else p&=~64;}} }
 int victim(u32 s){ if(val[s]!=255) for(int w=0;w<8;w++) if(!((val[s]>>w)&1)) return w;
   u8 p=plru[s]; if(!(p&1)) return !(p&2)? ((p&8)?1:0) : ((p&16)?3:2); return !(p&4)? ((p&32)?5:4) : ((p&64)?7:6); } };
static L1 ic,dc;
struct L2s{ u32 tag[2048][2]; u8 val[2048][2],dirty[2048][2]; u8 lru[2048]; double rdy[2048][2][2]; }; static L2s l2;
// fully associative shadow (3C) for the I side
struct FA{ std::unordered_map<u32,u32> m; std::vector<u32> t,p,n; u32 head,tail,cap,cnt; } ;
static u64 iCap,iConf,iComp; static std::unordered_map<u32,u64> faLast; static u64 faClock;
static double LAT_L2, LAT_M1, LAT_M2, SEC2, OVL; static int L2FM; static u64 l2evI,l2evD, memRd, memWr, l2wast;
static std::vector<std::pair<u32,u32>> m1r; static std::vector<std::pair<u32,u32>> m2r; static bool isM2(u32 l){ if(U(!m2r.empty())) for(auto&k:m2r) if(l>=k.first&&l<k.second) return true; if(l<(0x10000000>>5)) return false; for(auto&k:m1r) if(l>=k.first&&l<k.second) return false; return true; } // M1R=lo-hi,..: MEM2 ranges timed as MEM1
static double busFree,BUS; static void l2evict(u32 s,int w){ for(int k=0;k<2;k++) if((l2.dirty[s][w]>>k)&1){ memWr++; busFree=std::max(busFree,cyc)+BUS; } l2.val[s][w]=l2.dirty[s][w]=0; }
// returns stall-until time
static double l2sector(u32 l,double now,bool&hit,double lat){ u32 s=(l>>1)&2047,t=l>>12,k=l&1; int w=-1; for(int i=0;i<2;i++) if(l2.val[s][i]&&l2.tag[s][i]==t) w=i;
  if(w>=0){ l2.lru[s]=!w; if((l2.val[s][w]>>k)&1){ hit=true; return std::max(now+LAT_L2,l2.rdy[s][w][k]); } }
  else { w=!l2.val[s][0]?0:!l2.val[s][1]?1:l2.lru[s]; if(l2.val[s][w]) l2evict(s,w); l2.tag[s][w]=t; l2.lru[s]=!w; }
  hit=false; l2.val[s][w]|=1<<k; memRd++; double st=std::max(now,busFree); busFree=st+BUS; return l2.rdy[s][w][k]=std::max(now+lat,st+lat); }
static bool l2has(u32 l){ u32 s=(l>>1)&2047,t=l>>12; for(int i=0;i<2;i++) if(l2.tag[s][i]==t&&((l2.val[s][i]>>(l&1))&1)) return true; return false; }
static bool l2tag(u32 l){ u32 s=(l>>1)&2047,t=l>>12; for(int i=0;i<2;i++) if(l2.val[s][i]&&l2.tag[s][i]==t) return true; return false; }
static double l2read(u32 l,double now,bool&hit){ double lat=isM2(l)?LAT_M2:LAT_M1; bool tg=l2tag(l); double t=l2sector(l,now,hit,lat);
  if(!hit&&L2FM>=1&&!tg){ bool h; l2sector(l^1,now,h,lat); if(L2FM>=2){ u32 o=l^2; if(!l2has(o)){ l2sector(o,now,h,lat); if(!l2has(o^1)) l2sector(o^1,now,h,lat);} } }
  return t; }
static void l2write(u32 l){ u32 s=(l>>1)&2047,t=l>>12,k=l&1; int w=-1; for(int i=0;i<2;i++) if(l2.val[s][i]&&l2.tag[s][i]==t) w=i;
  if(w<0){ w=!l2.val[s][0]?0:!l2.val[s][1]?1:l2.lru[s]; if(l2.val[s][w]) l2evict(s,w); l2.tag[s][w]=t; }
  l2.lru[s]=!w; l2.val[s][w]|=1<<k; l2.dirty[s][w]|=1<<k; l2.rdy[s][w][k]=0; }
static void l2inv(u32 l){ u32 s=(l>>1)&2047,t=l>>12; for(int i=0;i<2;i++) if(l2.val[s][i]&&l2.tag[s][i]==t){ l2.val[s][i]&=~(1<<(l&1)); l2.dirty[s][i]&=~(1<<(l&1)); } }
static u32 curL=~0u; static double IMC,IMD;
static bool c3; static std::vector<u32> remap; // word index (MEM1 >> 2) -> remapped va, 0 = identity
static std::vector<u32> wcnt, edgeF; static std::vector<std::pair<u32,u32>> firstSeen; static bool wrec;
static inline u32 pal(u32 va){ return (va&0x1fffffff)>>5; }
static u32 faTick;
static std::vector<u32> bit; static void bitadd(u32 i,int v){ for(;i<bit.size();i+=i&-i) bit[i]+=v; } static u32 bitsum(u32 i){u32 s=0; for(;i;i-=i&-i) s+=bit[i]; return s;}
static void ifetch(u32 va){ u32 l=pal(va); if(l==curL) return; curL=l; u32 s=l&127; int w=ic.find(l); int cls=0;
  if(c3){ u32 now=++faTick; if(now>=bit.size()-1){ /*renumber*/ std::vector<std::pair<u64,u32>> v; for(auto&k:faLast) v.push_back({k.second,k.first}); std::sort(v.begin(),v.end()); std::fill(bit.begin(),bit.end(),0); faTick=0; for(auto&k:v){ faLast[k.second]=++faTick; bitadd(faTick,1);} now=++faTick; }
    auto it=faLast.find(l); if(it==faLast.end()) cls=1; else { u32 d=bitsum(now)-bitsum(it->second); cls=d>=1024?2:3; bitadd(it->second,-1);} faLast[l]=now; bitadd(now,1); }
  ZS&z=zs[Z]; if(L(w>=0)){ ic.touch(s,w); if(ic.rdy[s][w]>cyc){ z.ist+=ic.rdy[s][w]-cyc; cyc=ic.rdy[s][w]; } return; }
  z.l1i++; if(cls==1)iComp++; else if(cls==2)iCap++; else if(cls==3)iConf++;
  bool h; double t=l2read(l,cyc,h); if(!h) z.l2i++; if(wantPc){ PS&p=lnI[va&~31]; p.l1i++; if(!h)p.l2i++; }
  w=ic.victim(s); ic.tag[s][w]=l>>7; ic.val[s]|=1<<w; ic.touch(s,w); ic.rdy[s][w]=0;
  double st=t-cyc-OVL; if(st<0)st=0; z.ist+=st; cyc+=st; }
static int dfill(u32 l,double now,bool&h,double&t){ u32 s=l&127; t=l2read(l,now,h); int w=dc.victim(s);
  if((dc.val[s]>>w)&1 && (dc.dirty[s]>>w)&1) l2write((dc.tag[s][w]<<7)|s);
  dc.tag[s][w]=l>>7; dc.val[s]|=1<<w; dc.dirty[s]&=~(1<<w); dc.touch(s,w); dc.rdy[s][w]=t; return w; }
static std::unordered_map<u32,double> stD; static std::vector<u32> tch; static std::unordered_map<u32,double> stA0; static u32 curEA0; static inline void dstall(double d){ zs[Z].dst+=d; if(U(wantPc)){ stD[pc]+=d; stA0[curEA0>>13]+=d; } }
static std::unordered_map<u32,double> stS; static double stTot; static double storeBuf; static double tq[4]; static int STQ;
static inline bool cached(u32 va){ u32 t=va>>28; return t==8||t==9||(t==0); }
static inline void daccess(u32 va,bool wr){ if(U(!cached(va))) return; curEA0=va; if(U(!tch.empty())) tch[(va>>28)==9?0x6000+((va&0x3ffffff)>>10):(va&0x1ffffff)>>10]++; u32 l=pal(va),s=l&127; int w=dc.find(l); ZS&z=zs[Z];
  if(L(w>=0)){ dc.touch(s,w); if(wr) dc.dirty[s]|=1<<w; else if(U(dc.rdy[s][w]>cyc)){ dstall(dc.rdy[s][w]-cyc); cyc=dc.rdy[s][w]; } return; }
  bool h; double t; if(!wr&&tq[0]>cyc){ dstall(tq[0]-cyc); cyc=tq[0]; } w=dfill(l,cyc,h,t); z.l1d++; if(!wr)z.l1dl++; if(!h){ z.l2d++; if(!wr){ z.l2dl++; if(isM2(l)) z.l2dl2++; else z.l2dl1++; } }
  if(wantPc){ PS&p=pcD[pc]; p.l1d++; if(!h)p.l2d++; }
  if(wr){ dc.dirty[s]|=1<<w; if(storeBuf>cyc){ if(U(wantPc)) stS[pc]+=storeBuf-cyc; stTot+=storeBuf-cyc; cyc=storeBuf; } storeBuf=t; }    // one outstanding store miss, then stall
  else { double st=t-cyc-OVL; if(st>0){ dstall(st); cyc+=st; } dc.rdy[s][w]=0; } }
static u64 nTouch,nTouchMiss;
static int TQ; // outstanding dcbt misses the LSU takes before it stalls (Broadway: 1)
static int NOPF; static void dtouch(u32 va){ if(NOPF) return; if(!cached(va)) return; u32 l=pal(va); nTouch++; if(dc.find(l)>=0) return; nTouchMiss++; curEA0=va; bool h; double t; ZS&z=zs[Z];
  if(TQ==1){ if(tq[0]>cyc){ dstall(tq[0]-cyc); cyc=tq[0]; } } double now=std::max(cyc,tq[0]); int w=dfill(l,now,h,t); (void)w; tq[0]=t; z.l1d++; z.l1dl++; if(!h){ z.l2d++; z.l2dl++; if(isM2(l)) z.l2dl2++; else z.l2dl1++; } if(wantPc){ PS&p=pcD[pc]; p.l1d++; if(!h)p.l2d++; } }
static void dzero(u32 va){ if(!cached(va)) return; u32 l=pal(va),s=l&127; int w=dc.find(l); if(w<0){ w=dc.victim(s); if((dc.val[s]>>w)&1&&(dc.dirty[s]>>w)&1) l2write((dc.tag[s][w]<<7)|s); dc.tag[s][w]=l>>7; dc.val[s]|=1<<w; } dc.dirty[s]|=1<<w; dc.rdy[s][w]=0; dc.touch(s,w); }
static void dflush(u32 va,int k){ if(!cached(va)) return; u32 l=pal(va),s=l&127; int w=dc.find(l); if(w>=0){ dc.dirty[s]&=~(1<<w); if(k) dc.val[s]&=~(1<<w); } l2inv(l); }
static void iinv(u32 va){ u32 l=pal(va),s=l&127; int w=ic.find(l); if(w>=0) ic.val[s]&=~(1<<w); curL=~0u; }
// ---------------- branch prediction: 512 x 2-bit BHT
static u8 bht[512]; static std::unordered_map<u32,std::pair<u32,u32>> brP;
static double MISP;
static inline void brc(bool taken){ u8&b=bht[(pc>>2)&511]; bool p=b>=2; zs[Z].br++; if(U(wantPc)&&Z==40){ auto&m=brP[pc]; m.first++; m.second+=p!=taken; } if(p!=taken){ zs[Z].mis++; cyc+=MISP; } if(taken){if(b<3)b++;}else if(b)b--; }
// ---------------- MMIO
static u32 piIntsr,piIntmr=0xffffffff; static u16 viReg[128]; static u16 peCtl=3,peTok; static u32 hw[0x10000/4]; static bool wp61; static u64 wpBytes;
static double viNext; static u64 nVi,nDec,nExt,nSc,nFpu,unk;
static void intUpd(){ u32 v=0; for(int i=0;i<4;i++) if((viReg[0x18+2*i]&0x8000)&&(viReg[0x18+2*i]&0x1000)) v|=0x100; if((peCtl&5)==5) v|=0x200; if((peCtl&10)==10) v|=0x400; piIntsr=v; }
static u32 pfB,pfE,pfW; static u8 wpb[64]; static int wpn;
static void wpar(int sz,u64 v){ wpBytes+=sz; for(int i=sz-1;i>=0;i--) wpb[wpn++]=v>>(8*i);
 if(wpn>=32){ if(pfB){ u32 w=pfW&0x1fffffe0; if(w<pfB||w>pfE) w=pfB; u8*p=w>=0x10000000?M2+(w&0x3ffffff):M1+(w&0x1ffffff); memcpy(p,wpb,32); if(w==pfE) w=pfB; else w+=32; pfW=w; } memmove(wpb,wpb+32,wpn-32); wpn-=32; } if(sz==1){ wp61=(v==0x61); return; } if(sz==4&&wp61){ u32 a=(u32)v>>24; if(a==0x47||a==0x48){ peTok=v&0xffff; if(a==0x48){peCtl|=4; intUpd();} } else if(a==0x45&&(v&2)){ peCtl|=8; intUpd(); } } wp61=false; }
static u64 rmmio(u32 a,int sz){ u32 b=a&0x0fffffff;
  if((b&0xfffff000)==0x0c002000){ u32 o=(b&0xff)/2; if(o==0x16||o==0x17){ double fr=1.0-(viNext-cyc)/(729e6/59.94); int hl=(int)(fr*525); if(o==0x16) return hl+1; return 1; } if(sz==4) return ((u32)viReg[o]<<16)|viReg[o+1]; return viReg[o]; }
  if((b&0xfffff000)==0x0c003000){ if((b&0xff)==0) return piIntsr; if((b&0xff)==4) return piIntmr; if((b&0xff)==0x2c) return 0x20000000; if((b&0xff)==0xc) return pfB; if((b&0xff)==0x10) return pfE; if((b&0xff)==0x14) return pfW; return 0; }
  if((b&0xfffff000)==0x0c001000){ if((b&0xff)==0xa) return peCtl; if((b&0xff)==0xe) return peTok; return 0; }
  if((b&0xfffff000)==0x0c000000){ if((b&0xff)==0) return 0x0c; return 0; }
  if((b&0xfff00000)==0x08000000) return 0; unk++; return 0; }
static void wmmio(u32 a,int sz,u64 v){ u32 b=a&0x0fffffff;
  if((b&0xffffffe0)==0x0c008000){ wpar(sz,v); return; }
  if((b&0xfffff000)==0x0c002000){ u32 o=(b&0xff)/2; if(sz==4){ viReg[o]=v>>16; viReg[o+1]=v; } else viReg[o]=v; intUpd(); return; }
  if((b&0xfffff000)==0x0c003000){ if((b&0xff)==4) piIntmr=v; if((b&0xff)==0xc) pfB=v; if((b&0xff)==0x10) pfE=v; if((b&0xff)==0x14) pfW=v; return; }
  if((b&0xfffff000)==0x0c001000){ if((b&0xff)==0xa){ peCtl=(peCtl&12&~(v&12))|(v&3); intUpd(); } return; } }
// ---------------- memory
static inline u8* ram(u32 a){ u32 t=a>>28; if(L(t==8||t==0||t==0xc)){ if((a&0x0fffffff)<0x1800000) return M1+(a&0x0fffffff); if(t==0xc&&(a&0x0fffffff)>=0x08000000) return 0; }
  else if(t==9||t==0xd){ if((a&0x0fffffff)<0x4000000) return M2+(a&0x0fffffff); return 0; } else if((a&0xffffc000)==0xe0000000) return LC+(a&0x3fff); return 0; }
static void die(const char*m,u32 a){ fprintf(stderr,"DIE %s addr %08x pc %08x lr %08x icnt %llu r1 %08x\n",m,a,pc,lr,(unsigned long long)icnt,r[1]); extern void report(); report(); exit(3); }
static inline bool mm(u32 a){ return (a>>28)==0xc && (a&0x0fffffff)>=0x08000000; }
static inline u32 rd32(u32 a){ u8*p=ram(a); if(U(!p)){ if(mm(a)) return rmmio(a,4); if((a>>28)==0xd) return hw[(a&0xffff)>>2]; die("rd32",a);} daccess(a,0); if(U((a&31)>28)) daccess(a+3,0); u32 v; memcpy(&v,p,4); return __builtin_bswap32(v); }
static inline u32 rd16(u32 a){ u8*p=ram(a); if(U(!p)){ if(mm(a)) return rmmio(a,2); if((a>>28)==0xd) return 0; die("rd16",a);} daccess(a,0); if(U((a&31)>30)) daccess(a+1,0); u16 v; memcpy(&v,p,2); return __builtin_bswap16(v); }
static inline u32 rd8(u32 a){ u8*p=ram(a); if(U(!p)){ if(mm(a)||(a>>28)==0xd) return 0; die("rd8",a);} daccess(a,0); return *p; }
static inline u64 rd64(u32 a){ u8*p=ram(a); if(U(!p)) die("rd64",a); daccess(a,0); if(U((a&31)>24)) daccess(a+7,0); u64 v; memcpy(&v,p,8); return __builtin_bswap64(v); }
static u32 watchA;
static inline void wr32(u32 a,u32 v){ u8*p=ram(a); if(U(!p)){ if(mm(a)){wmmio(a,4,v);return;} if((a>>28)==0xd){hw[(a&0xffff)>>2]=v;return;} die("wr32",a);} daccess(a,1); if(U((a&31)>28)) daccess(a+3,1); u32 b=__builtin_bswap32(v); memcpy(p,&b,4); if(U(a==zoneAddr)) Z=v&63; }
static inline void wr16(u32 a,u32 v){ u8*p=ram(a); if(U(!p)){ if(mm(a)){wmmio(a,2,v&0xffff);return;} if((a>>28)==0xd) return; die("wr16",a);} daccess(a,1); u16 b=__builtin_bswap16(v); memcpy(p,&b,2); }
static inline void wr8(u32 a,u32 v){ u8*p=ram(a); if(U(!p)){ if(mm(a)){wmmio(a,1,v&0xff);return;} if((a>>28)==0xd) return; die("wr8",a);} daccess(a,1); *p=v; }
static inline void wr64(u32 a,u64 v){ u8*p=ram(a); if(U(!p)){ if(mm(a)){wmmio(a,4,v>>32);wmmio(a,4,(u32)v);return;} die("wr64",a);} daccess(a,1); if(U((a&31)>24)) daccess(a+7,1); u64 b=__builtin_bswap64(v); memcpy(p,&b,8); }
static inline double b2d(u64 v){double d;memcpy(&d,&v,8);return d;} static inline u64 d2b(double d){u64 v;memcpy(&v,&d,8);return v;}
static inline float b2f(u32 v){float d;memcpy(&d,&v,4);return d;} static inline u32 f2b(float d){u32 v;memcpy(&v,&d,4);return v;}
static float qld(u32 a,int t,int sc){ static const float k=1; (void)k; double s=std::ldexp(1.0,-(sc>=32?sc-64:sc)); switch(t){case 4:return rd8(a)*s;case 5:return rd16(a)*s;case 6:return (s8)rd8(a)*s;case 7:return (s16)rd16(a)*s;default:return b2f(rd32(a));} }
static void qst(u32 a,int t,int sc,double v){ double s=v*std::ldexp(1.0,(sc>=32?sc-64:sc)); switch(t){case 4:wr8(a,(u32)std::min(255.0,std::max(0.0,s)));break;case 5:wr16(a,(u32)std::min(65535.0,std::max(0.0,s)));break;case 6:wr8(a,(u32)(s32)std::min(127.0,std::max(-128.0,s)));break;case 7:wr16(a,(u32)(s32)std::min(32767.0,std::max(-32768.0,s)));break;default:wr32(a,f2b((float)v));} }
static inline int qsz(int t){ return t==4||t==6?1:t==5||t==7?2:4; }
static inline void setcr(int f,u32 v){ int s=28-4*f; cr=(cr&~(15u<<s))|(v<<s); }
static inline void rc0(u32 v){ setcr(0,((s32)v<0?8:v?4:2)|xerSO); }
static inline u32 mask(int mb,int me){ u32 a=0xffffffffu>>mb,b=0xffffffffu<<(31-me); return mb<=me?a&b:a|b; }
static inline u32 rol(u32 v,int n){ n&=31; return n?(v<<n)|(v>>(32-n)):v; }
static void exc(u32 vec,u32 ret){ spr[26]=ret; spr[27]=msr&0x87c0ffff; msr&=~0x04ef36u; msr&=~0x8000u; msr&=~0x2000u; npc=0x80000000|vec; }
static u64 tbr(){ return tb0+(u64)(cyc/12.0); }
static double fma1(double a,double c,double b){ return std::fma(a,c,b); }
static u32 mfspr(int n){ switch(n){ case 1:return (xerSO<<31)|(xerOV<<30)|(xerCA<<29)|xerBC; case 8:return lr; case 9:return ctr; case 22:return decAt<1e299?(u32)(s32)((decAt-cyc)/12):0x7fffffff; case 268:return (u32)tbr(); case 269:return tbr()>>32; case 921: return spr[921]&~0x7fu;
   case 920:return spr[920]; case 1017:return spr[1017]&~1u; } if(n==953||n==937) return (u32)icnt; if(n==958||n==942) return (u32)(u64)cyc; return spr[n]; }
static void mtspr(int n,u32 v){ switch(n){ case 1:xerSO=v>>31;xerOV=(v>>30)&1;xerCA=(v>>29)&1;xerBC=v&0x7f;return; case 8:lr=v;return; case 9:ctr=v;return; case 22:decAt=(s32)v>=0?cyc+12.0*v:cyc;return; } spr[n]=v; }
static const u32 BRK_NONE=1; static u32 fopenPc=1; static u32 stopPc=BRK_NONE; static int stopCnt; static std::vector<std::function<void()>> onFrame;
static std::vector<u32> prof; static int profZ=-1;
static void step(){
  const u8*ip=ram(pc); if(U(!ip)) die("ifetch",pc); u32 w; memcpy(&w,ip,4); w=__builtin_bswap32(w); ifetch(U(!remap.empty())&&(pc&0x1fffffff)<0x1800000&&remap[(pc&0x1ffffff)>>2]?remap[(pc&0x1ffffff)>>2]:pc); if(U(wrec)&&(pc&0x1fffffff)<0x1800000){ u32 i=(pc&0x1ffffff)>>2; if(!wcnt[i]++) firstSeen.push_back({i,(u32)icnt}); }
  npc=pc+4; if(U(!prof.empty())&&(profZ<0||Z==profZ)&&(pc&0x1fffffff)<0x1800000) prof[(pc&0x1ffffff)>>2]++; icnt++; zs[Z].n++; cyc+=IMC;
  u32 op=w>>26, d=(w>>21)&31, a=(w>>16)&31, b=(w>>11)&31; s32 si=(s16)w; u32 ui=w&0xffff;
  #define RA0 (a?r[a]:0)
  #define EA (RA0+si)
  #define NOFP if(U(!(msr&0x2000))){ nFpu++; exc(0x800,pc); break; }
  switch(op){
  case 4: { NOFP u32 x=(w>>1)&31,c=(w>>6)&31; double A0=f0[a],A1=f1[a],B0=f0[b],B1=f1[b],C0=f0[c],C1=f1[c];
    #define PS2(x0,x1) { float t0=(float)(x0),t1=(float)(x1); f0[d]=t0; f1[d]=t1; }
    switch(x){ case 10: PS2(A0+B1,C1) break; case 11: PS2(C0,A0+B1) break; case 12: PS2(A0*C0,A1*C0) break; case 13: PS2(A0*C1,A1*C1) break;
     case 14: PS2(fma1(A0,C0,B0),fma1(A1,C0,B1)) break; case 15: PS2(fma1(A0,C1,B0),fma1(A1,C1,B1)) break; case 18: PS2(A0/B0,A1/B1) break; case 20: PS2(A0-B0,A1-B1) break; case 21: PS2(A0+B0,A1+B1) break;
     case 23: PS2(A0>=0?C0:B0,A1>=0?C1:B1) break; case 24: PS2(1/B0,1/B1) break; case 25: PS2(A0*C0,A1*C1) break; case 26: PS2(1/std::sqrt(B0),1/std::sqrt(B1)) break;
     case 28: PS2(fma1(A0,C0,-B0),fma1(A1,C1,-B1)) break; case 29: PS2(fma1(A0,C0,B0),fma1(A1,C1,B1)) break; case 30: PS2(-fma1(A0,C0,-B0),-fma1(A1,C1,-B1)) break; case 31: PS2(-fma1(A0,C0,B0),-fma1(A1,C1,B1)) break;
     case 6: case 7: { u32 W=(w>>10)&1,I=(w>>7)&7; u32 q=spr[912+I]; int t=(q>>16)&7,sc=(q>>24)&63; u32 e=RA0+r[b]; f0[d]=qld(e,t,sc); f1[d]=W?1.0:qld(e+qsz(t),t,sc); break; }
     default: { u32 X=(w>>1)&1023; switch(X){ case 40: f0[d]=-B0;f1[d]=-B1;break; case 72: f0[d]=B0;f1[d]=B1;break; case 264: f0[d]=fabs(B0);f1[d]=fabs(B1);break;
       case 528: f0[d]=A0;f1[d]=B0;break; case 560: f0[d]=A0;f1[d]=B1;break; case 592: f0[d]=A1;f1[d]=B0;break; case 624: f0[d]=A1;f1[d]=B1;break;
       case 0: case 32: setcr(d>>2,A0<B0?8:A0>B0?4:A0==B0?2:1);break; case 64: case 96: setcr(d>>2,A1<B1?8:A1>B1?4:A1==B1?2:1);break; case 1014: dzero(RA0+r[b]); { u8*p=ram((RA0+r[b])&~31); memset(p,0,32);} break; default: die("op4",w);} } } break; }
  case 7: r[d]=r[a]*si; break; case 8: { u64 t=(u64)(u32)~r[a]+(u32)si+1; r[d]=t; xerCA=t>>32; break; }
  case 10: setcr(d>>2,(r[a]<ui?8:r[a]>ui?4:2)|xerSO); break; case 11: setcr(d>>2,((s32)r[a]<si?8:(s32)r[a]>si?4:2)|xerSO); break;
  case 12: case 13: { u64 t=(u64)r[a]+(u32)si; r[d]=t; xerCA=t>>32; if(op==13) rc0(t); break; }
  case 14: r[d]=RA0+si; break; case 15: r[d]=RA0+(si<<16); break;
  case 16: case 19: { if(op==19){ u32 X=(w>>1)&1023; if(X!=16&&X!=528){ if(X==0){ setcr(d>>2,(cr>>(28-4*(a>>2)))&15); break; } if(X==150) break; if(X==50){ msr=(msr&~0x87c0ffffu)|(spr[27]&0x87c0ffff); npc=spr[26]&~3u; break; }
        u32 x=(cr>>(31-a))&1,y=(cr>>(31-b))&1,z; switch(X){case 257:z=x&y;break;case 129:z=x&!y;break;case 289:z=!(x^y);break;case 225:z=!(x&y);break;case 33:z=!(x|y);break;case 449:z=x|y;break;case 417:z=x|!y;break;case 193:z=x^y;break;default:die("op19",w);z=0;} cr=(cr&~(1u<<(31-d)))|(z<<(31-d)); break; } }
      bool isb=op==16, isc=op==19&&((w>>1)&1023)==528; bool ok=true; if(!(d&4)&&!isc){ ctr--; ok=(ctr!=0)^((d>>1)&1); } if(!(d&16)) ok=ok&&(((cr>>(31-a))&1)==((d>>3)&1));
      if(!((d&4)&&(d&16))) brc(ok); u32 t=isb?((w&2)?0:pc)+(s32)(s16)(w&0xfffc):isc?ctr&~3u:lr&~3u; if(w&1) lr=pc+4; if(ok) npc=t; break; }
  case 17: nSc++; exc(0xc00,pc+4); break;
  case 18: { s32 o=((s32)(w<<6)>>6)&~3; if(w&1) lr=pc+4; npc=(w&2)?o:pc+o; break; }
  case 20: { u32 m=mask((w>>6)&31,(w>>1)&31); r[a]=(rol(r[d],b)&m)|(r[a]&~m); if(w&1) rc0(r[a]); break; }
  case 21: r[a]=rol(r[d],b)&mask((w>>6)&31,(w>>1)&31); if(w&1) rc0(r[a]); break;
  case 23: r[a]=rol(r[d],r[b]&31)&mask((w>>6)&31,(w>>1)&31); if(w&1) rc0(r[a]); break;
  case 24: r[a]=r[d]|ui; break; case 25: r[a]=r[d]|(ui<<16); break; case 26: r[a]=r[d]^ui; break; case 27: r[a]=r[d]^(ui<<16); break;
  case 28: r[a]=r[d]&ui; rc0(r[a]); break; case 29: r[a]=r[d]&(ui<<16); rc0(r[a]); break;
  case 31: { u32 X=(w>>1)&1023; bool rc=w&1; u32 ea=RA0+r[b];
    switch(X){
    case 0: setcr(d>>2,((s32)r[a]<(s32)r[b]?8:(s32)r[a]>(s32)r[b]?4:2)|xerSO); break; case 32: setcr(d>>2,(r[a]<r[b]?8:r[a]>r[b]?4:2)|xerSO); break; case 4: if(d==31) die("trap",w); break;
    #define ALU(dst,val) { r[dst]=(val); if(rc) rc0(r[dst]); break; }
    case 266: case 778: ALU(d,r[a]+r[b]) case 40: case 552: ALU(d,r[b]-r[a]) case 104: case 616: ALU(d,0u-r[a]) case 235: case 747: ALU(d,r[a]*r[b])
    case 75: ALU(d,(u32)(((s64)(s32)r[a]*(s32)r[b])>>32)) case 11: ALU(d,(u32)(((u64)r[a]*r[b])>>32))
    case 459: ALU(d,r[b]?r[a]/r[b]:0) case 491: ALU(d,(r[b]&&!(r[a]==0x80000000&&r[b]==~0u))?(u32)((s32)r[a]/(s32)r[b]):((s32)r[a]<0?~0u:0))
    #define CARRY(x,y,c) { u32 x_=(u32)(x),y_=(u32)(y); u64 t=(u64)x_+y_+(c); r[d]=t; xerCA=t>>32; if(X&512){ xerOV=((~(x_^y_)&(x_^(u32)t))>>31)&1; xerSO|=xerOV; } if(rc) rc0(r[d]); break; }
    case 10: case 522: CARRY(r[a],r[b],0) case 8: case 520: CARRY(~r[a],r[b],1) case 138: case 650: CARRY(r[a],r[b],xerCA) case 136: case 648: CARRY(~r[a],r[b],xerCA) case 202: case 714: CARRY(r[a],0,xerCA) case 200: case 712: CARRY(~r[a],0,xerCA) case 234: case 746: CARRY(r[a],~0u,xerCA) case 232: case 744: CARRY(~r[a],~0u,xerCA)
    case 28: ALU(a,r[d]&r[b]) case 60: ALU(a,r[d]&~r[b]) case 124: ALU(a,~(r[d]|r[b])) case 284: ALU(a,~(r[d]^r[b])) case 316: ALU(a,r[d]^r[b]) case 412: ALU(a,r[d]|~r[b]) case 444: ALU(a,r[d]|r[b]) case 476: ALU(a,~(r[d]&r[b]))
    case 24: ALU(a,(r[b]&32)?0:r[d]<<(r[b]&31)) case 536: ALU(a,(r[b]&32)?0:r[d]>>(r[b]&31))
    case 792: { u32 n=r[b]&63; s32 v=r[d]; xerCA=v<0&&(n>31||(n&&(v&((1u<<n)-1)))); ALU(a,n>31?v>>31:v>>n) }
    case 824: { s32 v=r[d]; xerCA=v<0&&b&&(v&((1u<<b)-1)); ALU(a,v>>b) }
    case 26: ALU(a,r[d]?__builtin_clz(r[d]):32) case 922: ALU(a,(s16)r[d]) case 954: ALU(a,(s8)r[d])
    case 19: r[d]=cr; break; case 144: { u32 m=0; for(int i=0;i<8;i++) if((w>>(12+i))&1) m|=15u<<(4*i); cr=(cr&~m)|(r[d]&m); break; }
    case 512: setcr(d>>2,(xerSO<<3)|(xerOV<<2)|(xerCA<<1)); xerSO=xerOV=xerCA=0; break;
    case 83: r[d]=msr; break; case 146: msr=r[d]; break; case 339: r[d]=mfspr(((w>>16)&31)|((w>>6)&0x3e0)); break; case 467: mtspr(((w>>16)&31)|((w>>6)&0x3e0),r[d]); break; case 371: r[d]=(((w>>16)&31)|((w>>6)&0x3e0))==269?tbr()>>32:(u32)tbr(); break;
    case 210: case 242: break; case 595: r[d]=0x80000000; break;
    case 20: r[d]=rd32(ea); resv=ea; resvOn=true; break; case 150: if(resvOn&&resv==ea){ wr32(ea,r[d]); setcr(0,2|xerSO);} else setcr(0,xerSO); resvOn=false; break;
    case 23: r[d]=rd32(ea); break; case 55: r[d]=rd32(ea); r[a]=ea; break; case 87: r[d]=rd8(ea); break; case 119: r[d]=rd8(ea); r[a]=ea; break; case 279: r[d]=rd16(ea); break; case 311: r[d]=rd16(ea); r[a]=ea; break; case 343: r[d]=(s16)rd16(ea); break; case 375: r[d]=(s16)rd16(ea); r[a]=ea; break;
    case 151: wr32(ea,r[d]); break; case 183: wr32(ea,r[d]); r[a]=ea; break; case 215: wr8(ea,r[d]); break; case 247: wr8(ea,r[d]); r[a]=ea; break; case 407: wr16(ea,r[d]); break; case 439: wr16(ea,r[d]); r[a]=ea; break;
    case 534: r[d]=__builtin_bswap32(rd32(ea)); break; case 790: r[d]=__builtin_bswap16(rd16(ea)); break; case 662: wr32(ea,__builtin_bswap32(r[d])); break; case 918: wr16(ea,__builtin_bswap16(r[d])); break;
    case 535: case 567: { NOFP f0[d]=f1[d]=b2f(rd32(ea)); if(X&32) r[a]=ea; break; } case 599: case 631: { NOFP f0[d]=b2d(rd64(ea)); if(X&32) r[a]=ea; break; }
    case 663: case 695: { NOFP wr32(ea,f2b((float)f0[d])); if(X&32) r[a]=ea; break; } case 727: case 759: { NOFP wr64(ea,d2b(f0[d])); if(X&32) r[a]=ea; break; } case 983: { NOFP wr32(ea,(u32)d2b(f0[d])); break; }
    case 278: case 246: dtouch(ea); break; case 86: dflush(ea,1); break; case 54: dflush(ea,0); break; case 470: dflush(ea,1); break; case 982: iinv(ea); break; case 1014: { u8*p=ram(ea&~31); if(!p) die("dcbz",ea); dzero(ea); memset(p,0,32); break; }
    case 598: case 854: case 566: break; default: die("op31",w); } break; }
  case 32: r[d]=rd32(EA); break; case 33: { u32 e=r[a]+si; r[d]=rd32(e); r[a]=e; break; } case 34: r[d]=rd8(EA); break; case 35: { u32 e=r[a]+si; r[d]=rd8(e); r[a]=e; break; }
  case 36: wr32(EA,r[d]); break; case 37: { u32 e=r[a]+si; wr32(e,r[d]); r[a]=e; break; } case 38: wr8(EA,r[d]); break; case 39: { u32 e=r[a]+si; wr8(e,r[d]); r[a]=e; break; }
  case 40: r[d]=rd16(EA); break; case 41: { u32 e=r[a]+si; r[d]=rd16(e); r[a]=e; break; } case 42: r[d]=(s16)rd16(EA); break; case 43: { u32 e=r[a]+si; r[d]=(s16)rd16(e); r[a]=e; break; }
  case 44: wr16(EA,r[d]); break; case 45: { u32 e=r[a]+si; wr16(e,r[d]); r[a]=e; break; }
  case 46: { u32 e=EA; for(u32 i=d;i<32;i++,e+=4) r[i]=rd32(e); cyc+=(32-d)*0.9; break; } case 47: { u32 e=EA; for(u32 i=d;i<32;i++,e+=4) wr32(e,r[i]); cyc+=(32-d)*0.9; break; }
  case 48: case 49: { NOFP u32 e=op==49?r[a]+si:EA; f0[d]=f1[d]=b2f(rd32(e)); if(op==49) r[a]=e; break; } case 50: case 51: { NOFP u32 e=op==51?r[a]+si:EA; f0[d]=b2d(rd64(e)); if(op==51) r[a]=e; break; }
  case 52: case 53: { NOFP u32 e=op==53?r[a]+si:EA; wr32(e,f2b((float)f0[d])); if(op==53) r[a]=e; break; } case 54: case 55: { NOFP u32 e=op==55?r[a]+si:EA; wr64(e,d2b(f0[d])); if(op==55) r[a]=e; break; }
  case 56: case 57: { NOFP u32 q=spr[912+((w>>12)&7)]; int t=(q>>16)&7,sc=(q>>24)&63; s32 o=(s32)(w<<20)>>20; u32 e=(op==57?r[a]:RA0)+o; f0[d]=qld(e,t,sc); f1[d]=(w&0x8000)?1.0:qld(e+qsz(t),t,sc); if(op==57) r[a]=e; break; }
  case 60: case 61: { NOFP u32 q=spr[912+((w>>12)&7)]; int t=q&7,sc=(q>>8)&63; s32 o=(s32)(w<<20)>>20; u32 e=(op==61?r[a]:RA0)+o; qst(e,t,sc,f0[d]); if(!(w&0x8000)) qst(e+qsz(t),t,sc,f1[d]); if(op==61) r[a]=e; break; }
  case 59: { NOFP u32 x=(w>>1)&31,c=(w>>6)&31; double v; switch(x){ case 18: v=f0[a]/f0[b]; cyc+=16; break; case 20: v=f0[a]-f0[b];break; case 21: v=f0[a]+f0[b];break; case 24: v=1/f0[b];break; case 25: v=f0[a]*f0[c];break; case 28: v=fma1(f0[a],f0[c],-f0[b]);break; case 29: v=fma1(f0[a],f0[c],f0[b]);break; case 30: v=-fma1(f0[a],f0[c],-f0[b]);break; case 31: v=-fma1(f0[a],f0[c],f0[b]);break; default: die("op59",w); v=0; } f0[d]=f1[d]=(float)v; break; }
  case 63: { NOFP u32 X=(w>>1)&1023,x=X&31,c=(w>>6)&31; if(x>=18){ double v; switch(x){ case 18: v=f0[a]/f0[b]; cyc+=30; break; case 20: v=f0[a]-f0[b];break; case 21: v=f0[a]+f0[b];break; case 23: v=f0[a]>=0?f0[c]:f0[b];break; case 25: v=f0[a]*f0[c];break; case 26: v=1/std::sqrt(f0[b]);break; case 28: v=fma1(f0[a],f0[c],-f0[b]);break; case 29: v=fma1(f0[a],f0[c],f0[b]);break; case 30: v=-fma1(f0[a],f0[c],-f0[b]);break; case 31: v=-fma1(f0[a],f0[c],f0[b]);break; default: die("op63a",w); v=0; } f0[d]=v; break; }
     switch(X){ case 0: case 32: setcr(d>>2,f0[a]<f0[b]?8:f0[a]>f0[b]?4:f0[a]==f0[b]?2:1); break; case 12: f0[d]=f1[d]=(float)f0[b]; break; case 14: case 15: { double v=f0[b]; s32 i=v!=v?0x80000000:v>=2147483647.0?0x7fffffff:v<=-2147483648.0?0x80000000:X==15?(s32)v:(s32)std::nearbyint(v); f0[d]=b2d(0xfff8000000000000ull|(u32)i); break; }
      case 40: f0[d]=-f0[b]; break; case 72: f0[d]=f0[b]; break; case 264: f0[d]=fabs(f0[b]); break; case 136: f0[d]=-fabs(f0[b]); break; case 583: f0[d]=b2d(0xfff8000000000000ull|fscr); break; case 711: fscr=(u32)d2b(f0[b]); break; case 38: case 70: case 134: break; default: die("op63",w); } break; }
  default: die("opcode",w); }
  pc=npc;
  if(U(cyc>=viNext)){ viNext+=729e6/59.94; nVi++; viReg[0x18]|=0x8000; intUpd(); }
  if(U(msr&0x8000)){ if(U(piIntsr&piIntmr)){ nExt++; exc(0x500,pc); pc=npc; } else if(U(cyc>=decAt)){ decAt=cyc+12.0*0x7fffffff; nDec++; exc(0x900,pc); pc=npc; } }
}
static std::map<u32,std::string> sym; static std::string symOf(u32 a){ auto it=sym.upper_bound(a); if(it==sym.begin()) return "?"; --it; return it->second; }
static std::map<u32,std::string> dsym; static std::string dsymOf(u32 a){ auto it=dsym.upper_bound(a); if(it==dsym.begin()) return "?"; --it; return it->second; } static int frames; static const char*zname[NZ]; static std::vector<std::string> zn;
void report(){ double n=frames?frames:1; ZS T; memset(&T,0,sizeof T); printf("frames %d instr/frame %.0f vi %llu dec %llu ext %llu sc %llu fpu %llu unk-mmio %llu\n",frames,icnt/n,(unsigned long long)nVi,(unsigned long long)nDec,(unsigned long long)nExt,(unsigned long long)nSc,(unsigned long long)nFpu,(unsigned long long)unk);
  printf("%-12s %9s %7s %7s %7s %7s %7s %7s | %8s %8s (cyc/insn i-stall, ld-stall) %8s %8s ms\n","zone","ki/frame","L1I/ki","L2I/ki","L1D/ki","L2D/ki","L2Dl/ki","mis/ki","ist","dst","ist_ms","dst_ms");
  std::vector<int> o; for(int i=0;i<NZ;i++) if(zs[i].n) o.push_back(i); std::sort(o.begin(),o.end(),[](int a,int b){return zs[a].n>zs[b].n;});
  auto pr=[&](const char*nm,ZS&z){ double k=z.n/1000.0; printf("%-12s %9.1f %7.2f %7.2f %7.2f %7.2f %7.2f %7.2f | %8.3f %8.3f %8.3f %8.3f\n",nm,k/n,z.l1i/k,z.l2i/k,z.l1d/k,z.l2d/k,z.l2dl/k,z.mis/k,z.ist/z.n,z.dst/z.n,z.ist/n/729e3,z.dst/n/729e3); };
  for(int i:o){ ZS&z=zs[i]; T.n+=z.n;T.l1i+=z.l1i;T.l2i+=z.l2i;T.l1d+=z.l1d;T.l2d+=z.l2d;T.l2dl+=z.l2dl;T.l1dl+=z.l1dl;T.mis+=z.mis;T.ist+=z.ist;T.dst+=z.dst; if(z.n/n>=2000) pr(i<(int)zn.size()?zn[i].c_str():"?",z); }
  pr("TOTAL",T); printf("model cycles/frame %.0f = %.2f ms; store stall %.2f ms, mem reads/frame %.0f writes %.0f; touch %llu miss %llu\n",cyc/n,cyc/n/729e3,stTot/n/729e3,memRd/n,memWr/n,(unsigned long long)(nTouch/n),(unsigned long long)(nTouchMiss/n));
  if(c3) printf("L1I 3C: compulsory %.0f capacity %.0f conflict %.0f per frame\n",iComp/n,iCap/n,iConf/n);
  if(!prof.empty()){ std::map<std::string,u64> F; std::vector<std::pair<u32,u32>> q; for(u32 i=0;i<prof.size();i++) if(prof[i]){ u32 a=0x80000000+i*4; F[a>=armLo&&a<armHi?"[J9]":a>=arm7Lo&&a<arm7Hi?"[J7]":symOf(a)]+=prof[i]; q.push_back({prof[i],a}); } std::vector<std::pair<u64,std::string>> v; for(auto&k:F) v.push_back({k.second,k.first}); std::sort(v.rbegin(),v.rend()); printf("--- instr by function /frame\n"); for(size_t i=0;i<v.size()&&i<40;i++) printf("%10.1f %s\n",v[i].first/n,v[i].second.c_str());
    if(getenv("PROFPC")){ std::sort(q.rbegin(),q.rend()); for(size_t i=0;i<q.size()&&i<60;i++) printf("%10.1f %08x %s\n",q[i].first/n,q[i].second,symOf(q[i].second).c_str()); } }
  if(wantPc){ std::map<std::string,PS> F; for(auto&k:lnI){ std::string s=k.first>=armLo&&k.first<armHi?"[JIT9 arena]":k.first>=arm7Lo&&k.first<arm7Hi?"[JIT7 arena]":symOf(k.first); PS&p=F[s]; p.l1i+=k.second.l1i; p.l2i+=k.second.l2i; p.ex++; }
    std::vector<std::pair<u32,std::string>> v; for(auto&k:F) v.push_back({k.second.l1i,k.first}); std::sort(v.rbegin(),v.rend()); printf("--- L1I misses by function (/frame): l1i l2i lines\n"); for(size_t i=0;i<v.size()&&i<45;i++) printf("%8.1f %8.1f %5u %s\n",v[i].first/n,F[v[i].second].l2i/n,F[v[i].second].ex,v[i].second.c_str());
    F.clear(); for(auto&k:pcD){ std::string s=k.first>=armLo&&k.first<armHi?"[JIT9 arena]":k.first>=arm7Lo&&k.first<arm7Hi?"[JIT7 arena]":symOf(k.first); PS&p=F[s]; p.l1d+=k.second.l1d; p.l2d+=k.second.l2d; }
    v.clear(); for(auto&k:F) v.push_back({k.second.l2d,k.first}); std::sort(v.rbegin(),v.rend()); printf("--- D misses by function (/frame): l2d l1d\n"); for(size_t i=0;i<v.size()&&i<30;i++) printf("%8.1f %8.1f %s\n",v[i].first/n,F[v[i].second].l1d/n,v[i].second.c_str());
    { std::vector<std::pair<u32,u32>> q; u64 tot=0; for(auto&k:brP){ q.push_back({k.second.second,k.first}); tot+=k.second.second; } std::sort(q.rbegin(),q.rend()); printf("--- sched mispredicts /frame %.0f\n",tot/n); for(size_t i=0;i<q.size()&&i<30;i++) printf("%8.1f of %8.1f %08x %s\n",q[i].first/n,brP[q[i].second].first/n,q[i].second,symOf(q[i].second).c_str()); }
    { // load stall by data region: merge neighbouring 8 KB pages
      std::map<u32,double> g(stA0.begin(),stA0.end()); struct R{u32 a,b;double s;}; std::vector<R> v2; double t1=0,t2=0; for(auto&k:g){ (k.first<<13)>=0x90000000?t2+=k.second:t1+=k.second; std::string sn; if(!v2.empty()&&k.first==v2.back().b+1&&(k.first<<13)>=0x81100000){ v2.back().b=k.first; v2.back().s+=k.second; } else v2.push_back({k.first,k.first,k.second}); }
      std::sort(v2.begin(),v2.end(),[](const R&a,const R&b){return a.s>b.s;}); printf("--- load stall by data region: MEM1 %.0f us MEM2 %.0f us\n",t1/n/729,t2/n/729); for(size_t i=0;i<v2.size()&&i<40;i++) printf("%8.1f us %08x-%08x %4u KB %s\n",v2[i].s/n/729,v2[i].a<<13,(v2[i].b+1)<<13,(v2[i].b+1-v2[i].a)*8,(v2[i].a<<13)<0x81100000?dsymOf((v2[i].a<<13)+0x1fff).c_str():""); }
    for(int kk=0;kk<2;kk++){ std::map<std::string,double> G; auto&M=kk?stS:stD; for(auto&k:M) G[k.first>=armLo&&k.first<armHi?"[JIT9 arena]":k.first>=arm7Lo&&k.first<arm7Hi?"[JIT7 arena]":symOf(k.first)]+=k.second; std::vector<std::pair<double,std::string>> x; for(auto&k:G) x.push_back({k.second,k.first}); std::sort(x.rbegin(),x.rend()); printf("--- %s stall us/frame by function\n",kk?"store":"load"); for(size_t i=0;i<x.size()&&i<24;i++) printf("%8.1f %s\n",x[i].first/n/729,x[i].second.c_str());
      std::vector<std::pair<double,u32>> y; for(auto&k:M) y.push_back({k.second,k.first}); std::sort(y.rbegin(),y.rend()); for(size_t i=0;i<y.size()&&i<45;i++) printf("  %7.1f %08x %s\n",y[i].first/n/729,y[i].second,symOf(y[i].second).c_str()); }
    std::vector<std::pair<u32,u32>> q; for(auto&k:pcD) q.push_back({k.second.l2d,k.first}); std::sort(q.rbegin(),q.rend()); printf("--- D misses by pc\n"); for(size_t i=0;i<q.size()&&i<70;i++) printf("%8.1f %8.1f %08x %s\n",q[i].first/n,pcD[q[i].second].l1d/n,q[i].second,symOf(q[i].second).c_str()); }
}
static u8* load(std::string p,size_t n){ u8*b=(u8*)calloc(1,n+64); FILE*f=fopen(p.c_str(),"rb"); if(!f||fread(b,1,n,f)<n/2){ perror(p.c_str()); exit(1);} fclose(f); return b; }
// bwsim <snapdir> <symfile (nm -C -n)> <zonenames,comma> <warm frames> <frames>
int main(int c,char**v){ std::string D=v[1]; M1=load(D+"/mem1.bin",24<<20); M2=load(D+"/mem2.bin",64<<20); LC=(u8*)calloc(1,16384);
  LAT_L2=optd("LAT_L2",9); LAT_M1=optd("LAT_M1",40); LAT_M2=optd("LAT_M2",128); BUS=optd("BUS",16); OVL=optd("OVL",2); L2FM=(int)optd("L2FM",0); IMC=optd("BASECPI",0.95); MISP=optd("MISP",4); TQ=(int)optd("TQ",1); for(int q=0;q<1;q++) if(getenv("M2R")){ char*p=strdup(getenv("M2R")); for(char*t=strtok(p,",");t;t=strtok(0,",")){ u32 a,b; sscanf(t,"%x-%x",&a,&b); m2r.push_back({pal(a),pal(b)}); } } if(getenv("M1R")){ char*p=strdup(getenv("M1R")); for(char*t=strtok(p,",");t;t=strtok(0,",")){ u32 a,b; sscanf(t,"%x-%x",&a,&b); m1r.push_back({pal(a),pal(b)}); } } if(getenv("TOUCH")) tch.assign(0x6000+0x10000,0); NOPF=(int)optd("NOPF",0); if(getenv("WREC")){ wrec=true; wcnt.assign(0x1800000/4,0); }
  if(getenv("REMAP")){ remap.assign(0x1800000/4,0); FILE*f=fopen(getenv("REMAP"),"rb"); u32 e[2]; while(fread(e,4,2,f)==2) remap[e[0]]=e[1]; fclose(f); } wantPc=optd("PCS",0); if(getenv("PROF")){ prof.assign(0x1800000/4,0); profZ=atoi(getenv("PROF")); } c3=optd("C3",0); if(c3) bit.assign(1<<22,0);
  { FILE*f=fopen(v[2],"r"); char l[1024]; u32 bp=0; while(fgets(l,sizeof l,f)){ char t; u32 a; int n=0; if(sscanf(l,"%x %c %n",&a,&t,&n)>=2&&n){ l[strcspn(l,"\n")]=0; std::string s=l+n; if(t=='t'||t=='T'||t=='W'||t=='w') sym[a]=s; if(strchr("bBdDrRsSgG",t)) dsym[a]=s; if(s=="s_cur.lto_priv.0"||s=="_ZL5s_cur.lto_priv.0"||s=="s_cur"){} if(s=="pzFrameTick()") bp=a; if(s=="fopen") fopenPc=a; if(s=="g_gxFenceNext") peTok=__builtin_bswap16(*(u16*)ram(a))-1; } } fclose(f); stopPc=bp;
   if(getenv("POKE")){ char*p=strdup(getenv("POKE")); for(char*t=strtok(p,",");t;t=strtok(0,",")){ char*q=strchr(t,'='); *q=0; f=fopen(v[2],"r"); bool ok=false; while(fgets(l,sizeof l,f)){ char ty; u32 a; int n=0; if(sscanf(l,"%x %c %n",&a,&ty,&n)>=2&&n){ l[strcspn(l,"\n")]=0; if(!strcmp(l+n,t)){ *(u32*)ram(a)=__builtin_bswap32(strtoul(q+1,0,0)); ok=true; } } } fclose(f); if(!ok){ fprintf(stderr,"POKE %s not found\n",t); exit(1);} } } }
  zoneAddr=opth("ZONEADDR",0); armLo=opth("A9LO",0); armHi=opth("A9HI",0); arm7Lo=opth("A7LO",0); arm7Hi=opth("A7HI",0);
  { char*s=strdup(v[3]); for(char*t=strtok(s,",");t;t=strtok(0,",")) zn.push_back(t); }
  { FILE*f=fopen((D+"/regs.txt").c_str(),"r"); int n; char h[32]; u64 tl=0,tu=0; while(fscanf(f,"%d %31s",&n,h)==2){ u64 x=strtoull(h,0,16); if(n<32) r[n]=x; else if(n<64){ f0[n-32]=f1[n-32]=b2d(x);} else switch(n){case 64:pc=x;break;case 65:msr=x;break;case 66:cr=x;break;case 67:lr=x;break;case 68:ctr=x;break;case 69:mtspr(1,x);break;case 108:case 109:case 110:case 111:spr[272+n-108]=x;break;case 112:spr[26]=x;break;case 113:spr[27]=x;break;case 114:tl=x;break;case 115:tu=x;break;} } fclose(f); tb0=(tu<<32)|tl; }
  // GQR: libogc programs GQR2..7 for u8/u16/s8/s16
  spr[914]=0x00040004; spr[915]=0x00050005; spr[916]=0x00060006; spr[917]=0x00070007; for(int i=0;i<8;i++){ char k[8]; sprintf(k,"GQR%d",i); spr[912+i]=opth(k,spr[912+i]); }
  spr[1011]=0x83900000; spr[920]=0xe0000000; spr[1017]=0x80000000; viReg[0x18]=0x1000; viNext=729e6/59.94*0.5; memset(viReg+0x1a,0,16);
  if(zoneAddr) Z=__builtin_bswap32(*(u32*)ram(zoneAddr))&63;
  int warm=atoi(v[4]),nf=atoi(v[5]); int fcount=-1; u64 lim=(u64)optd("MAXI",4e9);
  while(1){ if(U(pc==stopPc)){ fcount++; if(fcount==warm){ memset(zs,0,sizeof zs); lnI.clear(); pcD.clear(); stD.clear(); brP.clear(); stA0.clear(); stS.clear(); stTot=0; std::fill(prof.begin(),prof.end(),0); icnt=0; { double base=cyc; tb0+=(u64)(base/12); viNext-=base; if(decAt<1e299) decAt-=base; storeBuf=0; tq[0]=0; busFree=0; cyc=0; memset(ic.rdy,0,sizeof ic.rdy); memset(dc.rdy,0,sizeof dc.rdy); memset(l2.rdy,0,sizeof l2.rdy);} memRd=memWr=0; nTouch=nTouchMiss=0; iComp=iCap=iConf=0; frames=0; } else if(fcount>warm){ frames++; if(getenv("PERF")) fprintf(stderr,"frame %d icnt %llu cyc %.0f\n",frames,(unsigned long long)icnt,cyc); if(frames==nf) break; } }
    if(U(pc==fopenPc)){ r[3]=0; pc=lr&~3u; }
    step(); if(U(icnt>lim)) die("limit",0); }
  if(wrec){ FILE*f=fopen(getenv("WREC"),"wb"); for(auto&k:firstSeen){ u32 e[2]={k.first,wcnt[k.first]}; fwrite(e,4,2,f);} fclose(f); }
  if(!tch.empty()){ FILE*f=fopen(getenv("TOUCH"),"wb"); fwrite(tch.data(),4,tch.size(),f); fclose(f); }
  report(); }
