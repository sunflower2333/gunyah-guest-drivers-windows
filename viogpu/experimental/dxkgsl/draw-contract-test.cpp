/* SPDX-License-Identifier: MIT */
// Exact production recorders and packet encoder with modeled host/device discovery.
#include "host-draw-recording.inc"
#include "host-draw-encoder.inc"
#include <cstdlib>
#include <cstring>
#include <limits>

using namespace droidvm::adreno;

// Discovery only is modeled. These dimensions exercise the production A8xx
// register packers and cache placement; they do not describe an attached GPU.
extern "C" struct fd_dev_info fd_dev_info(const struct fd_dev_id *id)
{
   struct fd_dev_info info{};
   info.chip = id->gpu_id == 800 ? A8XX : A6XX;
   info.num_ccu = 1;
   info.props.instr_cache_size = 128;
   info.props.sysmem_per_ccu_depth_cache_size = 65536;
   info.props.sysmem_per_ccu_color_cache_size = 65536;
   return info;
}

extern "C" size_t encode_color_clear(uint32_t*,size_t,uint32_t,uint64_t,uint32_t,uint64_t,
                                     uint32_t,bool,const uint32_t[4],const uint32_t[4])
{
   return 0;
}

namespace {
unsigned checks = 0;
void check(bool valid, const char *name)
{
   ++checks;
   if (!valid) {
      std::printf("FAIL %s\n", name);
      std::exit(1);
   }
}
void error_cb(D3D12DDI_HRTCOMMANDLIST, HRESULT) {}

struct Fixture {
   Device device{};
   Allocation target_memory{0x100000, 65536};
   HeapStorage heap{&device, &target_memory, false};
   Resource target{&heap, 65536, 64, 64, 256, DXGI_FORMAT_R8G8B8A8_UNORM};
   RuntimeRoot root{&device, false};
   std::shared_ptr<GraphicsShader> vs = std::make_shared<GraphicsShader>();
   std::shared_ptr<GraphicsShader> ps = std::make_shared<GraphicsShader>();
   RuntimePipeline pipeline{&device, &root, {}, vs, ps, {0, 0, 0, 1, 15}, DXGI_FORMAT_R8G8B8A8_UNORM};
   RuntimeList list{&device, {}, D3D12DDI_COMMAND_QUEUE_FLAG_3D, {}, 1, {}, {}};

   Fixture()
   {
      device.report_list_error = error_cb;
      vs->registers.instruction_groups = ps->registers.instruction_groups = 1;
      vs->registers.vertex_id = 0;
      set_graphics_root({&list}, {&root});
      list.pipeline = &pipeline;
      list.render_target = &target;
      const D3D12DDI_VIEWPORT viewport{0, 0, 64, 64, 0, 1};
      const D3D12DDI_RECT scissor{0, 0, 64, 64};
      set_viewports({&list}, 1, &viewport);
      set_scissors({&list}, 1, &scissor);
      set_topology({&list}, D3D12DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      device.allocations.emplace(0x200000, Allocation{0x200000, 4096, 1024});
   }
   void index(DXGI_FORMAT format, uint64_t offset=0, UINT bytes=128)
   {
      const D3D12DDI_INDEX_BUFFER_VIEW view{0x200000 + offset, bytes, format};
      set_index_buffer({&list}, &view);
   }
   const RecordedDraw &draw(size_t i=0) const {return std::get<RecordedDraw>(list.operations.at(i));}
};

struct Decoded {
   std::vector<uint32_t> draw;
   uint32_t vertex_offset=0, instance_offset=0;
   unsigned draws=0, vertex_writes=0, instance_writes=0;
   std::vector<GraphicsDrawArguments> arguments;
};
// Independent packet parser: raw PM4 header counts and documented opcode /
// register numbers. It never calls an encoder or its generated field packers.
Decoded decode(const uint32_t *data, size_t words, bool single=true)
{
   Decoded result;
   size_t cursor=0;
   while (cursor<words) {
      const uint32_t header=data[cursor++];
      const unsigned type=header>>28;
      const unsigned count=type==7 ? header&0x3fff : header&0x7f;
      check((type==7 || type==4) && count<=words-cursor, "packet framing");
      const auto visit = [&](uint32_t reg, uint32_t value) {
         if (reg==0xa00e) {result.vertex_offset=value; ++result.vertex_writes;}
         if (reg==0xa00f) {result.instance_offset=value; ++result.instance_writes;}
      };
      if (type==7) {
         const unsigned opcode=(header>>16)&0x7f;
         if (opcode==0x38) {
            ++result.draws;
            result.draw.assign(data+cursor, data+cursor+count);
            check(count==3 || count==7,"draw packet length");
            result.arguments.push_back({data[cursor+2],data[cursor+1],
                                        result.vertex_offset,result.instance_offset});
         }
         // CP_CONTEXT_REG_BUNCH is a sequence of raw register/value pairs.
         if (opcode==0x5c) {
            check(!(count%2), "register bunch framing");
            for (unsigned i=0;i<count;i+=2) visit(data[cursor+i],data[cursor+i+1]);
         }
      } else {
         const uint32_t reg=(header>>8)&0x3ffff;
         for (unsigned i=0;i<count;++i) visit(reg+i,data[cursor+i]);
      }
      cursor+=count;
   }
   check((!single || result.draws==1) && result.vertex_writes==result.draws &&
         result.instance_writes==result.draws, "one draw and dynamic register writes");
   return result;
}

size_t encode(const RecordedDraw &draw, uint32_t *output, size_t capacity=1024)
{
   return encode_draw(output,capacity,800,0,1024*1024,draw.destination->address,draw.pitch,false,
      draw.rect.data(),draw.viewport.data(),&draw.raster,0x300000,&draw.vertex->registers,
      0x300080,&draw.pixel->registers,0x300ff8,draw.index_allocation?&draw.index:nullptr,&draw.arguments);
}
void verify_packet(const RecordedDraw &draw, const GraphicsDrawArguments &expected)
{
   std::array<uint32_t,1026> storage;
   storage.fill(0xdeadbeef);
   const size_t words=encode(draw,storage.data()+1);
   check(words && words<=1024 && storage[0]==0xdeadbeef && storage[words+1]==0xdeadbeef,
         "encoder writes exact bounded stream");
   const auto packet=decode(storage.data()+1,words);
   const bool indexed=draw.index_allocation!=nullptr;
   check(packet.draw.size()==(indexed?7:3) && packet.draw[1]==expected.instances && packet.draw[2]==expected.count,
         indexed?"indexed draw packet arguments":"nonindexed draw packet arguments");
   check(packet.vertex_offset==expected.vertex_offset,"vertex offset register");
   check(packet.instance_offset==expected.first_instance,"instance offset register");
   // SOURCE_SELECT is bits 6..7; INDEX_SIZE is bits 10..11.
   check(((packet.draw[0]>>6)&3)==unsigned(indexed?0:2),"index source selection");
   if (indexed) {
      check(packet.draw[3]==draw.index.first &&
            (uint64_t(packet.draw[4])|(uint64_t(packet.draw[5])<<32))==draw.index.address &&
            packet.draw[6]==draw.index.entries,"index range address and bound");
      check(((packet.draw[0]>>10)&3)==unsigned(draw.index.stride==4?2:1),"index width selection");
   }
   std::array<uint32_t,1024> small;
   small.fill(0xfeedface);
   check(!encode(draw,small.data(),words-1) &&
      std::all_of(small.begin(),small.end(),[](uint32_t word){return word==0xfeedface;}),
      "insufficient capacity is atomic");
}

void nonindexed()
{
   Fixture f;
   record_draw({&f.list},12,7,23,41);
   check(f.list.status==S_OK && f.list.operations.size()==1 && f.draw().arguments.count==12 &&
         f.draw().arguments.instances==7 && f.draw().arguments.vertex_offset==23 &&
         f.draw().arguments.first_instance==41 && !f.draw().index_allocation,
         "recording snapshots nonindexed arguments");
   verify_packet(f.draw(),{12,7,23,41});
   record_draw({&f.list},5,2,9,0); // A trailing partial primitive is legal.
   check(f.list.operations.size()==2 && f.draw().arguments.count==12 &&
         f.draw(1).arguments.count==5,"multiple draws retain independent snapshots");
   verify_packet(f.draw(1),{5,2,9,0});
   record_draw({&f.list},UINT32_MAX,UINT32_MAX,UINT32_MAX,UINT32_MAX);
   verify_packet(f.draw(2),{UINT32_MAX,UINT32_MAX,UINT32_MAX,UINT32_MAX});
}
void indexed()
{
   for (const auto format:{DXGI_FORMAT_R16_UINT,DXGI_FORMAT_R32_UINT}) {
      Fixture f;
      f.index(format,16,128);
      const unsigned stride=format==DXGI_FORMAT_R16_UINT?2:4;
      record_indexed_draw({&f.list},9,4,5,-17,29);
      check(f.list.status==S_OK && f.list.operations.size()==1 &&
            f.draw().index.address==0x200010 && f.draw().index.first==5 &&
            f.draw().index.entries==128/stride && f.draw().index.stride==stride &&
            f.draw().arguments.vertex_offset==static_cast<uint32_t>(-17),"indexed recorder preserves base and first");
      verify_packet(f.draw(),{9,4,static_cast<uint32_t>(-17),29});
      f.index(format,32,128);
      record_indexed_draw({&f.list},3,2,0,21,13);
      check(f.draw().index.address==0x200010 && f.draw(1).index.address==0x200020,
            "index binding is snapshotted per draw");
      verify_packet(f.draw(1),{3,2,21,13});
   }
}
void invalid()
{
   for (unsigned which=0;which<9;++which) {
      Fixture f; f.index(DXGI_FORMAT_R16_UINT);
      UINT count=3,first=0;
      switch(which) {
      case 0: first=63; break;
      case 1: first=UINT32_MAX; count=UINT32_MAX; break;
      case 2: f.list.index.Format=DXGI_FORMAT_UNKNOWN; break;
      case 3: ++f.list.index.BufferLocation; break;
      case 4: --f.list.index.SizeInBytes; break;
      case 5: f.list.index.BufferLocation=0; break;
      case 6: f.list.index.BufferLocation=0x2003fe; break; // view crosses logical buffer end
      case 7: f.list.index.BufferLocation=0x200400; break; // allocation padding is not a buffer
      case 8: f.list.index.BufferLocation=0x123400; break;
      }
      record_indexed_draw({&f.list},count,1,first,0,0);
      check(f.list.status==E_INVALIDARG && f.list.operations.empty(),"indexed range rejected atomically");
   }
   Fixture f;
   f.index(DXGI_FORMAT_R16_UINT,0,6);
   record_indexed_draw({&f.list},3,1,0,std::numeric_limits<int32_t>::min(),0);
   verify_packet(f.draw(),{3,1,0x80000000,0});
   // Encoder defense in depth for callers outside the recorder.
   auto draw=f.draw();
   for(unsigned which=0;which<7;++which) {
      draw=f.draw();
      switch(which) {
      case 0: draw.arguments.count=4; break;
      case 1: draw.arguments.count=0; break;
      case 2: draw.arguments.instances=0; break;
      case 3: draw.index.stride=3; break;
      case 4: ++draw.index.address; break;
      case 5: draw.index.first=UINT32_MAX; break;
      case 6: draw.index.address=UINT64_MAX-1; break;
      }
      std::array<uint32_t,1024> output; output.fill(0xdeadbeef);
      check(!encode(draw,output.data()) && std::all_of(output.begin(),output.end(),
            [](uint32_t word){return word==0xdeadbeef;}),"encoder rejects invalid arguments atomically");
   }
}
void noops_and_state()
{
   Fixture empty;
   empty.list.pipeline=nullptr;
   record_draw({&empty.list},0,100,0,0);
   record_indexed_draw({&empty.list},100,0,0,0,0);
   check(empty.list.status==S_OK && empty.list.operations.empty(),"zero draw is a no-op without bindings");
   for(unsigned which=0;which<6;++which) {
      Fixture f;
      switch(which) {
      case 0: f.list.closed=true; break;
      case 1: f.list.flags=D3D12DDI_COMMAND_QUEUE_FLAG_COPY; break;
      case 2: f.list.graphics_root=nullptr; break;
      case 3: f.list.render_target=nullptr; break;
      case 4: f.list.topology=D3D12DDI_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP; break;
      case 5: f.pipeline.color_format=DXGI_FORMAT_UNKNOWN; break;
      }
      record_draw({&f.list},6,2,0,0);
      check(f.list.status==DXGI_ERROR_UNSUPPORTED && f.list.operations.empty(),"unsupported graphics state rejected");
   }
   Fixture clipped;
   const D3D12DDI_RECT rect{-50,-50,-1,-1};
   set_scissors({&clipped.list},1,&rect);
   record_draw({&clipped.list},9,7,13,5);
   check(clipped.list.status==S_OK && clipped.list.operations.empty(),"empty scissor remains no-op");
}

struct BatchTrace {
   std::vector<GraphicsDrawArguments> draws;
   unsigned attempts=0,fail_at=0;
};
BatchTrace *active_trace=nullptr;
void batches()
{
   Fixture f;
   record_draw({&f.list},6,2,7,8);
   f.index(DXGI_FORMAT_R32_UINT);
   record_indexed_draw({&f.list},6,3,2,-5,9);
   record_draw({&f.list},9,4,13,14);
   std::array<uint32_t,1024> words{};
   Allocation command{0x500000,4096,0,words.data()},program{0x300000,4096};
   RuntimeQueue queue{&f.device,&command,&program};
   BatchTrace trace;
   active_trace=&trace;
   check(execute_operations(queue,f.list)==S_OK && trace.draws.size()==3,
         "batch forwards dynamic draw arguments");
   const GraphicsDrawArguments expected[]{{6,2,7,8},{6,3,static_cast<uint32_t>(-5),9},{9,4,13,14}};
   for(size_t i=0;i<3;++i) {
      const auto &actual=trace.draws[i];
      check(actual.count==expected[i].count && actual.instances==expected[i].instances &&
            actual.vertex_offset==expected[i].vertex_offset && actual.first_instance==expected[i].first_instance,
            "batch retains draw order and arguments");
   }
   trace={}; trace.fail_at=1;
   check(execute_operations(queue,f.list)==E_FAIL && trace.attempts==1 && trace.draws.empty(),
         "batch returns transport failure without retry");
   active_trace=nullptr;
}
}

namespace droidvm::adreno {
HRESULT upload_graphics_program(RuntimeQueue &queue,const RecordedDraw &draw,uint64_t &pixel_address)
{
   if(!queue.graphics_program) return E_FAIL;
   queue.graphics_vertex=draw.vertex; queue.graphics_pixel=draw.pixel;
   pixel_address=queue.graphics_program->address+128;
   return S_OK;
}
HRESULT submit_dispatch(RuntimeQueue&,const RecordedDispatch&) {return DXGI_ERROR_UNSUPPORTED;}
HRESULT test_render(RuntimeQueue &queue,const RenderReference *refs,size_t count,uint32_t bytes)
{
   check(active_trace && count>=3 && count<=5 && refs[0].allocation==queue.command &&
         refs[0].access==VIOGPU_WDDM_REFERENCE_READ && bytes && bytes<=4096 && !(bytes%4),
         "batch command range and references");
   if(++active_trace->attempts==active_trace->fail_at) return E_FAIL;
   bool program=false,target=false;
   for(size_t i=1;i<count;++i) {
      if(refs[i].allocation==queue.graphics_program) {
         program=true;
         check(refs[i].access==(VIOGPU_WDDM_REFERENCE_READ|VIOGPU_WDDM_REFERENCE_WRITE),"shader completion access");
      } else if(refs[i].allocation->address==0x100000) {
         target=true; check(refs[i].access==VIOGPU_WDDM_REFERENCE_WRITE,"target write access");
      } else {
         check(refs[i].allocation->address==0x200000 && refs[i].access==VIOGPU_WDDM_REFERENCE_READ,
               "index allocation read reference");
      }
   }
   check(program && target,"batch references draw resources");
   const auto decoded=decode(static_cast<const uint32_t*>(queue.command->map),bytes/4,false);
   active_trace->draws.insert(active_trace->draws.end(),decoded.arguments.begin(),decoded.arguments.end());
   return S_OK;
}
}
int main()
{
   nonindexed(); indexed(); invalid(); noops_and_state(); batches();
   std::printf("PASS %u draw contracts; exact recorder and packet encoder, no GPU execution\n",checks);
}
