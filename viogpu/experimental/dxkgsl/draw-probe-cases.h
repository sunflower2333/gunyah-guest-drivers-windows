/* SPDX-License-Identifier: MIT */
#pragma once
#include "adreno-compute-packet.h"
#include <array>

struct DrawProbeCase {
   GraphicsDrawArguments arguments{};
   unsigned index_stride=0;
   unsigned first_index=0;
   int32_t base_vertex=0;
   bool lower_right=false;
   std::array<uint32_t,8> indices{};
};

inline DrawProbeCase draw_probe_case(unsigned number)
{
   DrawProbeCase result;
   if(number==1) result.arguments={6,3,1,11};
   if(number==2) {result.arguments={3,2,3,7}; result.lower_right=true;}
   if(number>=3 && number<=6) {
      result.index_stride=number<=4?2:4;
      result.first_index=2;
      result.base_vertex=number==6?1:-2;
      result.lower_right=number==4 || number==6;
      result.indices=number==6?std::array<uint32_t,8>{11,13,2,3,4,0,0,0}:
                              std::array<uint32_t,8>{11,13,5,6,7,2,3,4};
      result.arguments={result.lower_right?3u:6u,number==4?4u:2u,
                        static_cast<uint32_t>(result.base_vertex),number==6?17u:9u};
   }
   return result;
}

// The probe checks the bytes it is about to submit, independently of the
// recorder/encoder. Only the fixed suite uses this observation gate.
inline bool draw_probe_packet_matches(const uint32_t *words,size_t count,unsigned number,uint64_t index_address)
{
   if(!words || number<1 || number>6) return false;
   const auto expected=draw_probe_case(number);
   uint32_t vertex=0,instance=0;
   unsigned draws=0,vertices=0,instances=0;
   size_t at=0;
   while(at<count) {
      const uint32_t header=words[at++];
      const unsigned type=header>>28;
      if(type!=4 && type!=7) return false;
      const unsigned length=header&(type==7?0x3fffu:0x7fu);
      if(length>count-at) return false;
      const auto reg=[&](uint32_t address,uint32_t value) {
         if(address==0xa00e) {vertex=value;++vertices;}
         if(address==0xa00f) {instance=value;++instances;}
      };
      if(type==4) {
         const uint32_t address=(header>>8)&0x3ffff;
         for(unsigned i=0;i<length;++i) reg(address+i,words[at+i]);
      } else {
         const unsigned opcode=(header>>16)&0x7f;
         if(opcode==0x5c) {
            if(length%2) return false;
            for(unsigned i=0;i<length;i+=2) reg(words[at+i],words[at+i+1]);
         }
         if(opcode==0x38) {
            ++draws;
            if(length!=(expected.index_stride?7u:3u) || (words[at]&0x3f)!=4 ||
               words[at+1]!=expected.arguments.instances || words[at+2]!=expected.arguments.count ||
               vertex!=expected.arguments.vertex_offset || instance!=expected.arguments.first_instance ||
               ((words[at]>>6)&3)!=(expected.index_stride?0u:2u)) return false;
            if(expected.index_stride && (words[at+3]!=expected.first_index ||
               (uint64_t(words[at+4])|(uint64_t(words[at+5])<<32))!=index_address ||
               words[at+6]!=expected.indices.size() ||
               ((words[at]>>10)&3)!=(expected.index_stride==2?1u:2u))) return false;
         }
      }
      at+=length;
   }
   return draws==1 && vertices==1 && instances==1;
}
