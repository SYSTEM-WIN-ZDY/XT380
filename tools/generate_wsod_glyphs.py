#!/usr/bin/env python3
"""Generate the fixed crash-screen atlas from the existing XJ380B.ttf with host FreeType."""
import ctypes as c
from pathlib import Path
class Generic(c.Structure): _fields_=[('data',c.c_void_p),('finalizer',c.c_void_p)]
class BBox(c.Structure): _fields_=[('xmin',c.c_long),('ymin',c.c_long),('xmax',c.c_long),('ymax',c.c_long)]
class Vector(c.Structure): _fields_=[('x',c.c_long),('y',c.c_long)]
class Metrics(c.Structure): _fields_=[(n,c.c_long) for n in ('width','height','horiBearingX','horiBearingY','horiAdvance','vertBearingX','vertBearingY','vertAdvance')]
class Bitmap(c.Structure): _fields_=[('rows',c.c_uint),('width',c.c_uint),('pitch',c.c_int),('buffer',c.POINTER(c.c_ubyte)),('num_grays',c.c_ushort),('pixel_mode',c.c_ubyte),('palette_mode',c.c_ubyte),('palette',c.c_void_p)]
class Slot(c.Structure): _fields_=[('library',c.c_void_p),('face',c.c_void_p),('next',c.c_void_p),('glyph_index',c.c_uint),('generic',Generic),('metrics',Metrics),('linearHoriAdvance',c.c_long),('linearVertAdvance',c.c_long),('advance',Vector),('format',c.c_uint),('bitmap',Bitmap),('bitmap_left',c.c_int),('bitmap_top',c.c_int)]
class Face(c.Structure): _fields_=[('num_faces',c.c_long),('face_index',c.c_long),('face_flags',c.c_long),('style_flags',c.c_long),('num_glyphs',c.c_long),('family_name',c.c_char_p),('style_name',c.c_char_p),('num_fixed_sizes',c.c_int),('available_sizes',c.c_void_p),('num_charmaps',c.c_int),('charmaps',c.c_void_p),('generic',Generic),('bbox',BBox),('units_per_EM',c.c_ushort),('ascender',c.c_short),('descender',c.c_short),('height',c.c_short),('max_advance_width',c.c_short),('max_advance_height',c.c_short),('underline_position',c.c_short),('underline_thickness',c.c_short),('glyph',c.POINTER(Slot))]
root=Path(__file__).resolve().parents[1]
ft=c.CDLL('libfreetype.so.6');lib=c.c_void_p();face=c.POINTER(Face)()
assert ft.FT_Init_FreeType(c.byref(lib))==0
assert ft.FT_New_Face(lib,str(root/'font/ttf/XJ380B.ttf').encode(),0,c.byref(face))==0
assert ft.FT_Set_Pixel_Sizes(face,0,32)==0
strings='XJ380 似乎遇到了不可恢复的问题错误代码：更多信息请访问：我们将会收集崩溃信息，您可以在片刻后关闭计算机电源。崩溃信息已保存，请关闭计算机电源。无法写入崩溃信息，请记录错误代码。正在收集故障信息保存待重启整理报告未保存'
codes=sorted(set(map(ord,strings))|set(range(32,127)))
lines=['#pragma once','// Rasterized from the existing Apache-2.0 Source Han Sans CN Bold asset','// font/ttf/XJ380B.ttf, using the host FreeType library. See resources/licenses/fonts.','// Fixed 32px glyphs; fatal rendering does not parse fonts or allocate.','namespace wsod_ui {','struct Glyph { unsigned code; unsigned short offset; unsigned char width, height, advance; signed char left, top; };','static const unsigned char pixels[] = {']
rows=[];data=[]
for cp in codes:
 assert ft.FT_Load_Char(face,cp,4)==0
 s=face.contents.glyph.contents;b=s.bitmap
 off=len(data)
 for y in range(b.rows):
  data.extend(b.buffer[y*b.pitch+x]>>4 for x in range(b.width))
 rows.append((cp,off,b.width,b.rows,s.advance.x//64,s.bitmap_left,s.bitmap_top))
# Nibbles keep the built-in fallback atlas small.
assert len(data)<131072
packed=bytes(data[i] | ((data[i+1] if i+1<len(data) else 0)<<4) for i in range(0,len(data),2))
for i in range(0,len(packed),32):lines.append('    '+','.join(str(x) for x in packed[i:i+32])+',')
lines+=['};','static const Glyph glyphs[] = {']
# Offsets in nibbles need 32 bits, adjust struct above.
lines[5]=lines[5].replace('unsigned short offset','unsigned offset')
lines += ['    {'+','.join(map(str,row))+'},' for row in rows]
lines+=['};','} // namespace wsod_ui','']
(root/'kernel/wsod').mkdir(exist_ok=True)
(root/'kernel/wsod/glyphs.h').write_text('\n'.join(lines))
print('WSOD atlas:',len(codes),'glyphs',len(packed),'bytes')
