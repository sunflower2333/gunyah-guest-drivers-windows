#include "host-draw-encoder.inc"
#include "draw-probe-cases.h"
#include <cstdio>
#include <cstdlib>
extern "C" struct fd_dev_info fd_dev_info(const struct fd_dev_id*) {
 struct fd_dev_info info{};info.chip=A8XX;info.num_ccu=1;info.props.instr_cache_size=128;
 info.props.sysmem_per_ccu_depth_cache_size=65536;info.props.sysmem_per_ccu_color_cache_size=65536;return info;
}
unsigned checks=0;
void check(bool valid,const char*name) {++checks;if(!valid){printf("FAIL %s\n",name);exit(1);}}
int64_t edge(int64_t ax,int64_t ay,int64_t bx,int64_t by,int64_t x,int64_t y) {
 return (bx-ax)*(y-ay)-(by-ay)*(x-ax);
}
bool reference_pixel(const DrawProbeCase &c,unsigned x,unsigned y) {
 for(unsigned first=0;first+2<c.arguments.count;first+=3) {
  int64_t vx[3],vy[3];
  for(unsigned j=0;j<3;++j) {
   const uint32_t id=c.index_stride?c.indices[c.first_index+first+j]+c.arguments.vertex_offset:
                                      c.arguments.vertex_offset+first+j;
   vx[j]=int64_t(id&1)*4*67;vy[j]=2*7-int64_t(id&2)*2*7;
  }
  const auto a=edge(vx[0],vy[0],vx[1],vy[1],2*x+1,2*y+1);
  const auto b=edge(vx[1],vy[1],vx[2],vy[2],2*x+1,2*y+1);
  const auto d=edge(vx[2],vy[2],vx[0],vy[0],2*x+1,2*y+1);
  if(edge(vx[0],vy[0],vx[1],vy[1],vx[2],vy[2]) &&
     ((a>=0 && b>=0 && d>=0)||(a<=0 && b<=0 && d<=0))) return true;
 }
 return false;
}
int main() {
 for(unsigned number=1;number<=6;++number) {
  auto c=draw_probe_case(number);
  GraphicsShaderState vs{},ps{};vs.instruction_groups=ps.instruction_groups=1;
  GraphicsRasterState raster{0,0,0,1,14};uint32_t rect[]{3,2,35,6};float vp[]{0,0,67,7,0,1};
  GraphicsDrawIndex index{0x200100,c.index_stride,c.first_index,8};std::array<uint32_t,1024> words{};
  const size_t count=encode_draw(words.data(),words.size(),800,0,1024*1024,0x100000,512,false,rect,vp,&raster,
        0x300000,&vs,0x300080,&ps,0x300ff8,c.index_stride?&index:nullptr,&c.arguments);
  check(count && draw_probe_packet_matches(words.data(),count,number,index.address),"real encoder matches live observation gate");
  for(unsigned changed=0;changed<5;++changed) {
   auto corrupt=words;
   bool mutated=false;
   for(size_t at=0;at<count;) {
    const unsigned type=corrupt[at]>>28,length=corrupt[at]&(type==7?0x3fff:0x7f),op=(corrupt[at]>>16)&0x7f;
    if(type==7 && op==0x38) {
     if(changed<3) {corrupt[at+1+changed]^=1;mutated=true;}

    }
    if(type==4 && changed>=3) {
     const unsigned address=(corrupt[at]>>8)&0x3ffff;
     for(unsigned i=0;i<length;++i)
      if(address+i==(changed==3?0xa00eu:0xa00fu)) {corrupt[at+1+i]^=1;mutated=true;}
    }
    if(type==7 && op==0x5c && changed>=3) {
     for(unsigned i=0;i<length;i+=2)
      if(corrupt[at+1+i]==(changed==3?0xa00eu:0xa00fu)) {corrupt[at+2+i]^=1;mutated=true;}
    }
    at+=length+1;
   }
   check(mutated && !draw_probe_packet_matches(corrupt.data(),count,number,index.address),"live observation gate rejects mutated draw");
  }
  unsigned pixels=0;
  for(unsigned y=0;y<7;++y) for(unsigned x=0;x<67;++x) {
   const bool inside=x>=3 && x<35 && y>=2 && y<6;
   const bool expected=inside && (!c.lower_right || (2*y+1)*67+(2*x+1)*7>=2*67*7);
   const bool actual=inside && reference_pixel(c,x,y);
   check(actual==expected,"shader/index/viewport software coverage oracle");pixels+=actual;
  }
  printf("case=%u pixels=%u lower_right=%u\n",number,pixels,c.lower_right);
 }
 printf("PASS %u live-draw host checks; no GPU execution\n",checks);
}
