"""Compare the production opaque-tile plan with an independent per-pixel compositor."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
ROOT = Path(__file__).resolve().parents[1]


class OcclusionTests(unittest.TestCase):
    def test_pixels_coverage_resume_and_bounded_storage(self):
        compiler = shutil.which('g++')
        if not compiler:
            self.skipTest('A host C++ compiler is required')
        with tempfile.TemporaryDirectory(prefix='xj380-occlusion-') as directory:
            work = Path(directory)
            source = work / 'plan.cpp'
            source.write_text(r'''
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
#include <graphics/occlusion.h>
struct Pixel { uint8_t r,g,b,a; };
struct Layer { int x,y; uint32_t width,height,pitch; std::vector<uint8_t> data; };
constexpr uint32_t width=223,height=179;

uint64_t draw(std::vector<Pixel> &out,const Layer &l,const G2DRect &r,std::vector<unsigned> *seen=nullptr)
{
 uint64_t count=0;
 for(int64_t y=std::max<int64_t>({0,l.y,r.y});y<std::min<int64_t>({height,int64_t(l.y)+l.height,int64_t(r.y)+r.height});++y)
  for(int64_t x=std::max<int64_t>({0,l.x,r.x});x<std::min<int64_t>({width,int64_t(l.x)+l.width,int64_t(r.x)+r.width});++x)
  {
   const auto *s=reinterpret_cast<const Pixel *>(l.data.data()+(y-l.y)*l.pitch+(x-l.x)*4);
   auto &d=out[y*width+x];
   if(seen)assert(++(*seen)[y*width+x]==1);
   ++count;
   if(s->a==255)d=*s;
   else if(s->a)
   { d.r=(s->r*s->a+d.r*(255-s->a))>>8;d.g=(s->g*s->a+d.g*(255-s->a))>>8;d.b=(s->b*s->a+d.b*(255-s->a))>>8; }
  }
 return count;
}
int main()
{
 uint32_t random=1234567;
 auto next=[&](){random^=random<<13;random^=random>>17;random^=random<<5;return random;};
 uint64_t saved=0;
 for(unsigned scenario=0;scenario<24;++scenario)
 {
  G2DRect damage{int32_t(scenario%17),int32_t(scenario%13),181,151};
  std::vector<Layer> layers;
  for(unsigned i=0;i<6;++i)
  {
   Layer l;
   l.x=i ? int(next()%80)-20 : 0;l.y=i ? int(next()%50)-10 : 0;
   l.width=i ? 90+next()%110 : width;l.height=i ? 80+next()%90 : height;
   l.pitch=l.width*4+12;l.data.assign(uint64_t(l.pitch)*l.height,0xa7);
   for(uint32_t y=0;y<l.height;++y)for(uint32_t x=0;x<l.width;++x)
   {
    Pixel p{uint8_t(next()),uint8_t(next()),uint8_t(next()),255};
    if(i && (x<3 || y<3 || x+3>=l.width || y+3>=l.height))p.a=(x+y)%2?127:0;
    if(i && scenario%3==0 && x==l.width/2 && y==l.height/2)p.a=0; // One transparent pixel forbids whole-tile culling.
    std::memcpy(l.data.data()+uint64_t(y)*l.pitch+x*4,&p,4);
   }
   layers.push_back(std::move(l));
  }
  std::vector<uint32_t> map(1026,0xdecafbad);
  gpu::OcclusionGrid plan;assert(plan.initialize(damage,map.data()+1,map.size()-2));
  for(unsigned i=0;i<layers.size();++i)
  {
   const auto &l=layers[i];G2DSurfaceView v{{l.width,l.height,l.pitch,G2D_RGBA8888,G2D_ALPHA_STRAIGHT},
                                        const_cast<uint8_t *>(l.data.data()),l.data.size(),G2D_ACCESS_READ};
   plan.cover(i+1,l.x,l.y,v);
  }
  assert(map.front()==0xdecafbad && map.back()==0xdecafbad);
  std::vector<Pixel> expected(width*height,{9,17,31,71}),actual=expected;
  uint64_t original=0,visible=0;
  for(unsigned i=0;i<layers.size();++i)
  {
   const auto &l=layers[i];original+=draw(expected,l,damage);
   gpu::OcclusionGrid::Cursor cursor{};std::vector<unsigned> seen(width*height);
   unsigned rectangles=0;G2DRect rect{};
   while(true)
   {
    auto proposed=cursor;
    if(!plan.next({l.x,l.y,l.width,l.height},i+1,proposed,rect))break;
    auto retry=cursor;G2DRect again{};
    assert(plan.next({l.x,l.y,l.width,l.height},i+1,retry,again));
    assert(!std::memcmp(&rect,&again,sizeof(rect))); // PENDING leaves the original cursor unconsumed.
    visible+=draw(actual,l,rect,&seen);cursor=proposed;assert(++rectangles<=1024);
   }
  }
  assert(!std::memcmp(actual.data(),expected.data(),actual.size()*sizeof(Pixel)));
  assert(visible<=original);saved+=original-visible;
 }
 assert(saved>100000);
 // All five same-sized opaque layers overlap: only the top one needs drawing.
 gpu::OcclusionGrid plan;std::array<uint32_t,64> map{};
 const G2DRect full{0,0,192,160};assert(plan.initialize(full,map.data(),map.size()));
 std::vector<Pixel> pixels(full.width*full.height,{1,2,3,255});
 G2DSurfaceView view{{full.width,full.height,full.width*4,G2D_RGBA8888,G2D_ALPHA_STRAIGHT},pixels.data(),pixels.size()*4,G2D_ACCESS_READ};
 for(unsigned i=1;i<=5;++i)plan.cover(i,0,0,view);
 for(unsigned i=1;i<=5;++i)
 {
  gpu::OcclusionGrid::Cursor c{};G2DRect r{};
  assert(plan.next(full,i,c,r)==(i==5));
  if(i==5){assert(r.width==full.width && r.height==full.height);assert(!plan.next(full,i,c,r));}
 }
 // Optional scratch exhaustion draws conservatively and writes no out-of-bounds cell.
 map.fill(0xbadf00d);assert(!plan.initialize(full,map.data(),1));
 assert(std::all_of(map.begin(),map.end(),[](uint32_t v){return v==0xbadf00d;}));
 gpu::OcclusionGrid::Cursor c{};G2DRect r{};assert(plan.next(full,1,c,r) && !std::memcmp(&r,&full,sizeof(r)));
 std::printf("Occlusion: exact alpha/padding/offset pixels, nonoverlapping spans, retry and storage bounds; %llu hidden pixels skipped\n",
             static_cast<unsigned long long>(saved));
}
''')
            binary = work / 'plan'
            subprocess.run([compiler, '-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-fno-pie', '-no-pie',
                            '-idirafter', str(ROOT / 'include'), str(source), '-o', str(binary)], check=True, timeout=60)
            subprocess.run([binary], check=True, timeout=30, env={**os.environ,
                           'ASAN_OPTIONS': 'detect_leaks=1', 'UBSAN_OPTIONS': 'halt_on_error=1'})


if __name__ == '__main__':
    unittest.main()
