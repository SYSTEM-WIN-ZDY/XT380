"""Check transparent sheet margins against a per-pixel oracle, including padding."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

class AlphaBoundsTests(unittest.TestCase):
    def test_random_sparse_opaque_and_unaligned_rows(self):
        with tempfile.TemporaryDirectory(prefix='xj380-alpha-bounds-') as directory:
            work=Path(directory)
            (work/'bounds.cpp').write_text(r'''
#include <graphics/alpha_bounds.h>
#include <vector>
#include <cassert>
#include <cstdint>
#include <algorithm>
int main()
{
    uint32_t random=912341;
    auto next=[&] { random ^= random<<13; random ^= random>>17; return random ^= random<<5; };
    for (unsigned test=0;test<4000;++test) {
        const unsigned w=1+next()%127, h=1+next()%73, pitch=w*4+next()%17;
        // No valid padding follows the final pixel; ASan detects overreads.
        std::vector<uint8_t> bytes(1+(h-1)*pitch+w*4, 255);
        auto *pixels=bytes.data()+1;
        unsigned left=w,top=h,right=0,bottom=0;
        for(unsigned y=0;y<h;++y) for(unsigned x=0;x<w;++x) {
            unsigned alpha=test%4==0 ? 0 : test%4==1 ? 255 : (next()%47==0 ? 1+next()%255 : 0);
            pixels[y*pitch+x*4+3]=alpha;
            if(alpha) { left=std::min(left,x); top=std::min(top,y);right=std::max(right,x+1);bottom=std::max(bottom,y+1); }
        }
        G2DSurfaceView v{{w,h,pitch,G2D_RGBA8888,G2D_ALPHA_STRAIGHT},pixels,bytes.size()-1,G2D_ACCESS_READ};
        auto b=gpu::sheet_alpha_bounds(v);
        if(!right) assert(!b.width && !b.height);
        else assert(b.x==int(left) && b.y==int(top) && b.width==right-left && b.height==bottom-top);
    }
}
''')
            binary=work/'bounds'
            subprocess.run(['g++','-std=c++17','-O2','-g','-Wall','-Wextra','-Werror',
                            '-fsanitize=address,undefined','-fno-pie','-no-pie','-idirafter',str(ROOT/'include'),
                            str(work/'bounds.cpp'),'-o',str(binary)],check=True)
            subprocess.run([str(binary)],check=True,timeout=30,
                           env={**os.environ,'ASAN_OPTIONS':'detect_leaks=1','UBSAN_OPTIONS':'halt_on_error=1'})

if __name__=='__main__':unittest.main()
