/*
* Copyright (c) 2026, NVIDIA CORPORATION. All rights reserved.
*
* Permission is hereby granted, free of charge, to any person obtaining a
* copy of this software and associated documentation files (the "Software"),
* to deal in the Software without restriction, including without limitation
* the rights to use, copy, modify, merge, publish, distribute, sublicense,
* and/or sell copies of the Software, and to permit persons to whom the
* Software is furnished to do so, subject to the following conditions:
*
* The above copyright notice and this permission notice shall be included in
* all copies or substantial portions of the Software.
*
* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
* IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
* FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
* THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
* LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
* FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
* DEALINGS IN THE SOFTWARE.
*/
// Hex tiling (docs/features/hex-tiling.md): hides the repetition of a tiled
// texture. The maths is Remix Plus's (RemixProjGroup/dxvk-remix, by sparkles,
// GitHub Kim2091, used with permission; ce6552b78, "Hide texture repetition
// with hex tiling"): src/dxvk/shaders/rtx/utility/hex_tiling.h.
//
// Equilateral triangles cover the texture plane; their corners are the
// centres of hexagonal cells, and each cell shows the texture from a place of
// its own (and turned by an angle of its own). A point mixes the cells at its
// triangle's corners, by its barycentric coordinates raised to a sharpness.
// The grid is Heitz and Neyret's ("High-Performance By-Example Noise using a
// Histogram-Preserving Blending Operator", 2018).
//
// This file holds the maths alone (no bindings): tests/pathtrace/hex_tiling.cpp
// has a C++ twin of it. scene.glsl reads the textures.
#ifndef HEX_TILING_GLSL
#define HEX_TILING_GLSL

// A surface's settings (scene/hex_tiling.h hexFields; 0: off): bits 0-15 the
// cells per unit of the texture's coordinates in 1/2048, 16-22 sharpness
// (1-64), 24-28 half the height influence, 29 turned cells, 30 the normal map
// alone (water: its colour and thickness maps are not tiled).
const uint hexTurned=0x20000000u,hexNormalsAlone=0x40000000u;
// Cells with less weight than this are not read.
const float hexLeast=1./256;
const float hexRow=.8660254037844386; // sqrt(3) / 2

// The cells that cover a point of the texture's coordinates.
struct HexCells {
  vec3 weight; // of the three at the triangle's corners, 0: not read
  ivec2 base;  // the triangle's lower left cell
  bool upper;  // which half of the parallelogram it is
  // How far, in the texture's coordinates, the point is from where a second
  // cell shows (0: it does here).
  float margin;
};
// Where one of them reads the texture.
struct HexCell { vec2 uv, turn; }; // turn: cosine, sine
// A 32-bit mixing hash (two multiply-xorshift rounds, constants from Chris
// Wellons' hash-prospector, public domain).
uint hexHash(uint v) {
  v^=v>>16;v*=0x21f0aaadu;v^=v>>15;v*=0x735a2d97u;v^=v>>15;
  return v;
}
uint hexCombine(uint hash,uint v) { return hexHash(hash^(v+0x9e3779b9u)); }
// Turns a vector of the coordinates (a distance, a gradient) into the turned
// texture's, and a tangent-space vector read there back.
vec2 hexTurn(vec2 turn,vec2 v) { return vec2(turn.x*v.x-turn.y*v.y,turn.y*v.x+turn.x*v.y); }
vec2 hexTurnBack(vec2 turn,vec2 v) { return vec2(turn.x*v.x+turn.y*v.y,turn.x*v.y-turn.y*v.x); }

float hexPerUnit(uint settings) { return float(settings&0xffffu)/2048; }
float hexHeights(uint settings) { return float((settings>>24)&31u)*2; }
HexCells hexCells(uint settings,vec2 uv) {
  HexCells h;
  float cells=hexPerUnit(settings),sharpness=float((settings>>16)&127u);
  float y=uv.y*cells/hexRow,x=uv.x*cells-.5*y;
  vec2 base=floor(vec2(x,y)),part=vec2(x,y)-base;
  h.base=ivec2(base);
  h.upper=part.x+part.y>=1;
  vec3 w=h.upper?vec3(part.x+part.y-1,1-part.y,1-part.x):vec3(1-part.x-part.y,part.x,part.y);
  float most=max(w.x,max(w.y,w.z)),middle=w.x+w.y+w.z-most-min(w.x,min(w.y,w.z));
  // A second cell shows where its share is above hexLeast. Moving by d
  // changes a barycentric coordinate by at most d * cells / hexRow.
  float shows=pow(hexLeast,1/sharpness);
  h.margin=max(shows*most-middle,0)*hexRow/(cells*(1+shows));
  w=pow(max(w/most,vec3(0)),vec3(sharpness));
  w=mix(w,vec3(0),lessThan(w,vec3(hexLeast)));
  h.weight=w/(w.x+w.y+w.z);
  return h;
}
HexCell hexCell(uint settings,HexCells h,vec2 uv,int corner) {
  bool both=corner==0&&h.upper;
  ivec2 cell=h.base+ivec2(corner==1||both?1:0,corner==2||both?1:0);
  uint hash=hexCombine(hexCombine(0u,uint(cell.x)),uint(cell.y));
  float angle=(settings&hexTurned)!=0u?float(hexHash(hash)>>8)*(6.2831853/16777216.):0;
  HexCell c;
  c.turn=vec2(cos(angle),sin(angle));
  // From the cell's centre: the coordinates stay small however far uv is.
  vec2 centre=vec2(float(cell.x)+.5*float(cell.y),float(cell.y)*hexRow)/hexPerUnit(settings);
  c.uv=hexTurn(c.turn,uv-centre)+vec2(hash&0xffffu,hash>>16)/65536.;
  return c;
}
// The higher cell wins at a border, so that a stone there is shown whole or
// not at all; heights 0 to 1. A cell of weight 0 stays out.
vec3 hexHigher(vec3 weight,vec3 heights,float influence) {
  float highest=max(heights.x,max(heights.y,heights.z));
  weight*=exp(influence*(heights-highest));
  return weight/(weight.x+weight.y+weight.z);
}
#endif
