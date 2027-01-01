// Presampled light pools per world cell (ReGIR: RT Gems II ch. 23; RTXDI).
// Shading points register the (jittered) cell they look up; the next frame's
// presample pass fills each registered cell with K light-tree samples drawn
// for the whole cell, and a candidate becomes one slot load instead of a
// root-to-leaf descent. Each slot stores the leaf and its exact tree PMF for
// the cell, so a uniformly chosen slot is a sample of that PMF. The cell
// weights are conservative over the cell box (expanded by the lookup jitter)
// and ignore the receiver normal, so every light that can reach a point
// looking up the cell has a nonzero PMF: estimators stay unbiased, and cells
// not presampled yet fall back to the tree.
layout(buffer_reference,std430,buffer_reference_align=16) buffer RegirCells { uvec4 data[]; };
layout(buffer_reference,std430,buffer_reference_align=8) buffer RegirSlots { uvec2 data[]; };
const uint regirProbes=8u,regirNone=0xffffffffu;
uint regirKey(ivec3 cell) {
  return max(1u,hash(hash(uint(cell.x))^hash(uint(cell.y)+0x9e3779b9u)^hash(uint(cell.z)+0x85ebca6bu)));
}
// Stochastic lookup: the cell under the point offset by up to half a cell.
ivec3 regirCell(vec3 p,inout uint state) {
  vec3 jitter=vec3(lightRandom(state),lightRandom(state),lightRandom(state))-.5;
  return ivec3(floor(p*uintBitsToFloat(frame.regirConfig.z)+jitter));
}
// First slot of the cell's pool, or regirNone when it was not presampled.
uint regirFind(ivec3 cell) {
  if(frame.regirRead==0)return regirNone;
  RegirCells cells=RegirCells(frame.regirRead);
  uint key=regirKey(cell),mask=frame.regirConfig.x-1;
  for(uint i=0;i<regirProbes;++i) {
    uvec4 entry=cells.data[(key+i)&mask];
    if(entry.w==key&&ivec3(entry.xyz)==cell)return ((key+i)&mask)*frame.regirConfig.y;
    if(entry.w==0)break;
  }
  return regirNone;
}
// Request the cell's pool for the next frame (a full table only loses pools).
void regirRegister(ivec3 cell) {
  RegirCells cells=RegirCells(frame.regirWrite);
  uint key=regirKey(cell),mask=frame.regirConfig.x-1;
  for(uint i=0;i<regirProbes;++i) {
    uint slot=(key+i)&mask;
    uint owner=cells.data[slot].w;
    if(owner==0)owner=atomicCompSwap(cells.data[slot].w,0u,key);
    if(owner==0){cells.data[slot].xyz=uvec3(cell);return;}
    if(owner==key)return;
  }
}
// With the light grid (rtx.native.pathtrace.regirGrid) a cell keeps a list of
// lamps instead: 112 different ones, each with its exact chance, and 16 slots
// drawn anew every frame that stand for all the others. Pixels that share a
// cell then share next to no error: 64 random slots a cell, however well
// drawn, were an error all of its pixels had in common, seen as patches that
// flicker. The cells stay in one table from frame to frame, and each lamp of a
// list remembers how many of the shadow rays towards it from the cell arrived.
// What the list holds and remembers changes only the noise: a lamp in the list
// comes with the list's chance, any other with the drawn slots'.
//
// Table (regirRead): an entry is the cell (19 bits an axis, 3 of facing, 4 of
// level), the frame that last looked it up (bit 31: it has a list) and its key;
// behind the entries a word a cell for the drawn slots' shadow rays, then the
// counters: picks, black picks, cells filled, lookups without a list.
// Lists (regirSlots), 128 words of each a cell: the running sum of the chances;
// the lamp's leaf and the share of light that arrives (8 bits); and its shadow
// rays (16 bits) and how many arrived, or a drawn slot's density.
layout(buffer_reference,std430,buffer_reference_align=4) buffer RegirWords { uint data[]; };
const uint cellSlots=128u,cellLamps=112u,cellDrawn=16u,cellListed=0x80000000u;
const float cellNear=20.; // cells from the eye within which they have regirCellSize; twice as large at twice that
bool regirLists() { return (frame.regirConfig.w&2u)!=0u; }
uint cellKey(uvec2 packedCell) { return max(1u,hash(hash(packedCell.x)^hash(packedCell.y+0x9e3779b9u))); }
float cellPerUnit(uint level) { return uintBitsToFloat(frame.regirConfig.z)*uintBitsToFloat((127u-level)<<23); }
uvec2 cellPack(ivec3 cell,uint face,uint level) {
  uvec3 c=uvec3(cell)&0x7ffffu;
  return uvec2(c.x|c.y<<19,c.y>>13|c.z<<6|face<<25|level<<28);
}
void cellUnpack(uvec2 bits,out ivec3 cell,out uint face,out uint level) {
  uvec3 c=uvec3(bits.x&0x7ffffu,bits.x>>19|(bits.y&63u)<<13,(bits.y>>6)&0x7ffffu);
  cell=ivec3(c<<13)>>13;face=(bits.y>>25)&7u;level=bits.y>>28;
}
// The cell's list, or regirNone without one: a new cell has its list a frame
// later. A normal of 0: any facing (a point of the air).
uint cellPool(vec3 p,vec3 n,uint state) {
  float away=distance(p,frame.eye.xyz)*cellPerUnit(0u)/cellNear;
  uint level=uint(min(log2(max(away,1.))+lightRandom(state),15.));
  vec3 jitter=vec3(lightRandom(state),lightRandom(state),lightRandom(state))-.5;
  vec3 at=floor(p*cellPerUnit(level)+jitter);
  if(!all(lessThan(abs(at),vec3(262144.))))return regirNone;
  uvec2 wanted=cellPack(ivec3(at),dot(n,n)>0?lightGuideFace(n):6u,level);
  uint key=cellKey(wanted),mask=frame.regirConfig.x-1u,now=frame.config.z&~cellListed,free=regirNone;
  RegirCells cells=RegirCells(frame.regirRead);
  // Cells that go leave holes: all probes are looked at.
  for(uint i=0;i<regirProbes;++i) {
    uint slot=(key+i)&mask;
    uvec4 entry=cells.data[slot];
    if(entry.w==key) {
      if(entry.xy!=wanted)return regirNone; // being entered, or another cell of the same key
      // (Read while the entry is being written, z is still 0: no list.)
      if((entry.z&~cellListed)!=now)cells.data[slot].z=(entry.z&cellListed)|now;
      return (entry.z&cellListed)!=0u?slot*cellSlots:regirNone;
    }
    if(entry.w==0u&&free==regirNone)free=slot;
  }
  if(free!=regirNone&&atomicCompSwap(cells.data[free].w,0u,key)==0u)cells.data[free].xyz=uvec3(wanted,now);
  return regirNone;
}
// The slot the last regirSample took (or regirWeighed kept) and the share of
// its lamp's light that arrives in the cell: 1 without lists.
uint regirPicked=regirNone;float regirSeen=1;
// A pick of a list and its shadow ray. All rays count until there are enough,
// then one in sixteen.
void regirTrain(uint picked,vec3 visibility,uint state) {
  if(!regirLists()||picked==regirNone)return;
  uint cell=picked/cellSlots,slot=picked%cellSlots,arrived=any(greaterThan(visibility,vec3(0)))?1u:0u;
  RegirWords table=RegirWords(frame.regirRead),lists=RegirWords(frame.regirSlots);
  uint counters=frame.regirConfig.x*5u;
  state=hash(state^0x7365656eu);
  if((state&0xfc0u)==0u) {
    atomicAdd(table.data[counters],1u);
    if(arrived==0u)atomicAdd(table.data[counters+1u],1u);
  }
  bool drawn=slot>=cellLamps;
  uint at=drawn?frame.regirConfig.x*4u+cell:(cell*3u+2u)*cellSlots+slot;
  uint rays=(drawn?table.data[at]:lists.data[at])>>16;
  if(rays>=0x7000u||(rays>=64u&&(state&15u)!=0u))return;
  if(drawn)atomicAdd(table.data[at],0x10000u+arrived);else atomicAdd(lists.data[at],0x10000u+arrived);
}
// A cell's pool for this point: looks up and registers the jittered cell.
uint regirPool(vec3 p,vec3 n,uint state) {
  if(frame.regirConfig.w==0)return regirNone;
  uint lookup=hash(state^0x52656749u);
  if(regirLists())return cellPool(p,n,lookup);
  ivec3 cell=regirCell(p,lookup);
  regirRegister(cell);
  return regirFind(cell);
}
// Slot for a variate u in [0,1): slots are stratified over the tree in order.
bool regirSample(uint pool,float u,out uint leaf,out float pmf) {
  if(regirLists()) {
    leaf=regirPicked=regirNone;pmf=0;regirSeen=1;
    RegirWords lists=RegirWords(frame.regirSlots);
    uint base=pool*3u,total=lists.data[base+cellSlots-1u];
    if(total==0u)return false; // no light for the cell
    uint x=min(uint(u*float(total)),total-1u),low=0u,high=cellSlots-1u;
    while(low<high) {
      uint middle=(low+high)>>1;
      if(x<lists.data[base+middle])high=middle;else low=middle+1u;
    }
    uint share=lists.data[base+low]-(low>0u?lists.data[base+low-1u]:0u),lamp=lists.data[base+cellSlots+low];
    leaf=lamp&0xffffffu;regirSeen=float(lamp>>24)*(1./255.);regirPicked=pool+low;
    pmf=float(share)/float(total);
    if(low>=cellLamps)pmf*=float(cellDrawn)*uintBitsToFloat(lists.data[base+2u*cellSlots+low]);
    return pmf>0;
  }
  uvec2 slot=RegirSlots(frame.regirSlots).data[pool+min(uint(u*float(frame.regirConfig.y)),frame.regirConfig.y-1)];
  leaf=slot.x;pmf=uintBitsToFloat(slot.y);
  return leaf!=regirNone&&pmf>0;
}
// Light-tree weight for any point in a box, any normal: emitter power over
// the squared box-to-cluster distance, with the estimators' regularization
// and conservative orientation cone culling over the combined boxes.
// hold2: squared distances under it count as it.
float regirWeight(LightNode node,vec3 lo,vec3 hi,float hold2) {
  vec3 halfSize=.5*(node.maximum.xyz-node.minimumPower.xyz);
  vec3 cellHalf=.5*(hi-lo);
  vec3 delta=.5*(node.maximum.xyz+node.minimumPower.xyz)-.5*(lo+hi);
  vec3 nearest=max(abs(delta)-halfSize-cellHalf,vec3(0));
  float near2=dot(nearest,nearest),radius2=dot(halfSize,halfSize),d2=dot(delta,delta);
  float combinedRadius=sqrt(radius2)+length(cellHalf);
  float coneWeight=lightConeWeight(node,delta,d2,combinedRadius);
  if(coneWeight<=0)return 0;
  float distance2=max(max(sqrt(near2*d2),.01*radius2),hold2);
  return localFalloff(near2)*node.minimumPower.w*coneWeight/max(max(distance2,node.maximum.w),1e-12);
}
float regirWeight(LightNode node,vec3 lo,vec3 hi) { return regirWeight(node,lo,hi,0); }
// Directly seen surfaces with rtx.native.pathtrace.regirPrimary: several slots
// of the pool, weighed for the point and its normal, and one kept.
uint regirCandidates() { return frame.regirConfig.w>>8; }
// Resampled importance sampling: the kept leaf, and the chance that stands for
// it (its weight times the candidates over the sum of weight over chance). The
// slots come four at a time from the given pool and from others looked up
// around the point: what the slots of one pool have in common (a light a slot
// too many or too few) every pixel using it shares, a patch that flickers.
// Pools that are not there yet are left out; whether one is does not depend on
// what it holds. A list's lamp counts by the light that arrives from it, too.
bool regirWeighed(LightNodes nodes,uint pool,vec3 p,vec3 n,inout uint state,out uint leaf,out float pmf) {
  uint candidates=regirCandidates(),drawn=0;
  float total=0,kept=0,keptSeen=1;leaf=regirNone;pmf=0;
  uint keptSlot=regirNone;
  for(uint first=0;first<candidates;first+=4u) {
    if(first>0u) {
      state=hash(state^0x9e3779b9u);
      pool=regirPool(p,n,state);
      if(pool==regirNone)continue;
    }
    uint here=min(candidates-first,4u);
    drawn+=here;
    for(uint i=0;i<here;++i) {
      uint one;float chance;
      if(!regirSample(pool,(float(i)+lightRandom(state))/float(here),one,chance))continue;
      float target=lightWeight(nodes.data[one],p,n)*regirSeen;
      if(target<=0)continue;
      float weight=target/chance;
      total+=weight;
      if(lightRandom(state)*total<weight){leaf=one;kept=target;keptSeen=regirSeen;keptSlot=regirPicked;}
    }
  }
  regirSeen=keptSeen;regirPicked=keptSlot;
  if(leaf==regirNone||total<=0)return false;
  pmf=kept*float(drawn)/total;
  return pmf>0;
}
#ifdef REGIR_PRESAMPLE_PASS
// The light grid (scene/light_grid.h): the light tree's leaves by world cell,
// in cells of three sizes, and all of them in one list; its address is in
// indirectFallbackPad0/1 (frame.lightGrid in gpu.h).
struct GridCell { ivec3 cell; uint key; uint first; uint count; float power; uint level; };
layout(buffer_reference,std430,buffer_reference_align=4) readonly buffer GridWords { uint data[]; };
const uint gridLevels=3u,gridProbes=16u,gridNear=8u,gridLists=gridLevels*gridNear;
const uint gridHeader=16u;
uint gridKey(ivec3 cell,uint level) {
  return max(1u,hash(hash(uint(cell.x)+level*0x632be5abu)^hash(uint(cell.y)+0x9e3779b9u)^hash(uint(cell.z)+0x85ebca6bu)));
}
// Fills a cell's list, one workgroup a cell (its invocations take two slots or
// draws each). 128 draws from the grid may join the list: the best of them take
// the places of its weakest lamps, for the cell's box and before shadows, so
// that a strong lamp nothing arrives from stays known as one. 128 further draws
// stand for the lamps outside the list. Never the same draws: a lamp would be
// outside the list only when it was not drawn, and its light be missing.
// Draws are by power, evenly spread over the lists they come from (the grid's
// cells around the pool's, the 2x2x2 of each size nearest to it, and all lamps,
// each size as likely as the others), and a draw's chance counts every list the
// lamp is in: any lit leaf can come.
const uint cellDraws=128u;
shared uint gridFirst[gridLists],gridCount[gridLists];shared float gridPower[gridLists];
shared uint cellLeaf[cellSlots],drawLeaf[cellDraws],drawOrder[cellDraws],cellShare[cellSlots];
shared float cellTarget[cellSlots],cellScore[cellSlots],drawTarget[cellDraws],drawShare[cellDraws];
ivec3 gridBase(GridWords grid,vec3 center,uint level) { return ivec3(floor(center*uintBitsToFloat(grid.data[4u+level*4u])-.5)); }
void gridFind(GridWords grid,vec3 center,uint list) {
  uint level=list/gridNear,corner=list%gridNear,capacity=grid.data[0];
  ivec3 cell=gridBase(grid,center,level)+ivec3(corner&1u,(corner>>1)&1u,corner>>2);
  uint key=gridKey(cell,level);
  gridFirst[list]=gridCount[list]=0;gridPower[list]=0;
  for(uint i=0;i<gridProbes;++i) {
    uint at=gridHeader+((key+i)&(capacity-1u))*8u,owner=grid.data[at+3u];
    if(owner==0)break;
    if(owner==key&&ivec3(grid.data[at],grid.data[at+1u],grid.data[at+2u])==cell&&grid.data[at+7u]==level) {
      gridFirst[list]=grid.data[at+4u];gridCount[list]=grid.data[at+5u];gridPower[list]=uintBitsToFloat(grid.data[at+6u]);
      break;
    }
  }
}
// The lamp for a variate v in [0,1), and its chance.
uint gridDraw(GridWords grid,LightNodes nodes,vec3 center,float v,out float chance) {
  float sums[gridLevels],lists=1; // the list of all lamps
  for(uint level=0;level<gridLevels;++level) {
    sums[level]=0;
    for(uint corner=0;corner<gridNear;++corner)sums[level]+=gridPower[level*gridNear+corner];
    if(sums[level]>0)lists+=1;
  }
  v=min(v*lists,lists-1e-4);
  uint pick=uint(v),first=0,count=grid.data[2],items=grid.data[1];
  float u=min(v-float(pick),.99999994);
  for(uint level=0;level<gridLevels;++level) {
    if(sums[level]<=0)continue;
    if(pick==0u) {
      float rest=u*sums[level];
      for(uint corner=0;corner<gridNear;++corner) {
        uint list=level*gridNear+corner;
        if(gridPower[list]<=0)continue;
        first=gridFirst[list];count=gridCount[list];u=min(rest/gridPower[list],.99999994);
        if(rest<gridPower[list])break;
        rest-=gridPower[list];
      }
      break;
    }
    --pick;
  }
  uint low=0,high=count-1u;
  while(low<high) {
    uint middle=(low+high)/2u;
    if(u<uintBitsToFloat(grid.data[items+(first+middle)*2u+1u]))high=middle;else low=middle+1u;
  }
  uint leaf=grid.data[items+(first+low)*2u];
  LightNode node=nodes.data[leaf];
  float power=node.minimumPower.w;
  vec3 at=.5*(node.maximum.xyz+node.minimumPower.xyz);
  chance=power/uintBitsToFloat(grid.data[3]);
  for(uint level=0;level<gridLevels;++level) {
    ivec3 offset=ivec3(floor(at*uintBitsToFloat(grid.data[4u+level*4u])))-gridBase(grid,center,level);
    if(sums[level]>0&&all(greaterThanEqual(offset,ivec3(0)))&&all(lessThanEqual(offset,ivec3(1))))chance+=power/sums[level];
  }
  chance/=lists;
  return leaf;
}
// A lamp's weight for the cell: distances within the box count as half its
// diagonal's (a lamp in the box would otherwise take every pick, also of the
// places it does not light), and lamps behind the facing count less, not
// nothing: a normal may lean from it. -1: no light.
float cellWeight(LightNode node,vec3 lo,vec3 hi,uint face) {
  float radius=.5*length(hi-lo),weight=regirWeight(node,lo,hi,.25*radius*radius);
  if(face<6u) {
    vec3 delta=.5*(node.maximum.xyz+node.minimumPower.xyz)-.5*(lo+hi);
    float along=(face&1u)!=0u?delta[face/2u]:-delta[face/2u];
    weight*=clamp((along+radius)/(length(delta)+radius),.1,1);
  }
  return weight>0?weight:-1;
}
void cellFill(uint entry,uint me) {
  uvec4 cell=RegirCells(frame.regirRead).data[entry];
  if(cell.w==0u)return;
  RegirWords table=RegirWords(frame.regirRead),lists=RegirWords(frame.regirSlots);
  GridWords grid=GridWords(uint64_t(frame.indirectFallbackPad0)|(uint64_t(frame.indirectFallbackPad1)<<32));
  LightNodes nodes=LightNodes(frame.lightNodes);
  uint age=(frame.config.z-cell.z)&~cellListed;
  if(age>16u) { // nobody looked it up lately
    barrier();
    if(me==0u)table.data[entry*4u+2u]=table.data[entry*4u+3u]=0u;
    return;
  }
  bool fresh=(cell.z&cellListed)==0u,moved=frame.regirWrite!=0;
  ivec3 place;uint face,level;cellUnpack(cell.xy,place,face,level);
  // The cell box plus the lookup jitter (half a cell on every side).
  float size=1/cellPerUnit(level);
  vec3 lo=(vec3(place)-.5)*size,hi=(vec3(place)+1.5)*size,center=.5*(lo+hi);
  uint base=entry*3u*cellSlots,rays[2],state=hash((entry*64u+me)^hash(frame.config.z^0x70726573u));
  if(me<gridLists)gridFind(grid,center,me);
  // What the list held, by today's lights. After the light tree was built anew
  // (regirWrite: the leaves' new places) a leaf is translated first.
  for(uint k=0;k<2u;++k) {
    uint slot=me+k*64u,leaf=regirNone;float target=-1;rays[k]=0u;
    if(slot>=cellLamps)continue;
    if(!fresh) {
      leaf=lists.data[base+cellSlots+slot]&0xffffffu;
      if(moved) {
        RegirWords remap=RegirWords(frame.regirWrite);
        leaf=leaf<remap.data[0]?remap.data[leaf+1u]-1u:regirNone;
      }
      if(leaf<grid.data[5]) {
        LightNode node=nodes.data[leaf];
        if(node.links.w==1u)target=cellWeight(node,lo,hi,face);
      }
      if(target>0)rays[k]=lists.data[base+2u*cellSlots+slot];
    }
    cellLeaf[slot]=target>0?leaf:regirNone;cellTarget[slot]=target;
  }
  barrier();
  if(moved) { // two leaves may have become one: it stays once
    bool twice[2];
    for(uint k=0;k<2u;++k) {
      uint slot=me+k*64u;twice[k]=false;
      if(slot<cellLamps&&cellTarget[slot]>0)for(uint i=0;i<slot;++i)twice[k]=twice[k]||cellLeaf[i]==cellLeaf[slot];
    }
    barrier();
    for(uint k=0;k<2u;++k)if(twice[k]){cellLeaf[me+k*64u]=regirNone;cellTarget[me+k*64u]=-1;rays[k]=0u;}
    barrier();
  }
  uint kept[2];float keptTarget[2];
  for(uint k=0;k<2u;++k){uint slot=min(me+k*64u,cellLamps-1u);kept[k]=cellLeaf[slot];keptTarget[k]=cellTarget[slot];}
  // The draws that may join: not in the list yet, each lamp once.
  for(uint k=0;k<2u;++k) {
    uint draw=me*2u+k;float chance;
    uint leaf=gridDraw(grid,nodes,center,(float(draw)+lightRandom(state))/float(cellDraws),chance);
    float target=cellWeight(nodes.data[leaf],lo,hi,face);
    for(uint i=0;i<cellLamps;++i)if(cellLeaf[i]==leaf)target=-1;
    drawLeaf[draw]=leaf;drawTarget[draw]=target;drawOrder[draw]=regirNone;
  }
  barrier();
  bool again[2];
  for(uint k=0;k<2u;++k) {
    uint draw=me*2u+k;again[k]=false;
    for(uint i=0;i<draw;++i)again[k]=again[k]||drawLeaf[i]==drawLeaf[draw];
  }
  barrier();
  for(uint k=0;k<2u;++k)if(again[k])drawTarget[me*2u+k]=-1;
  barrier();
  for(uint k=0;k<2u;++k) {
    uint draw=me*2u+k,rank=0u;float target=drawTarget[draw];
    if(target<=0)continue;
    for(uint i=0;i<cellDraws;++i)if(drawTarget[i]>target||(drawTarget[i]==target&&i<draw))++rank;
    drawOrder[rank]=draw;
  }
  barrier();
  // The n-th weakest place against the n-th best draw.
  for(uint k=0;k<2u;++k) {
    uint slot=me+k*64u,rank=0u;
    if(slot>=cellLamps)continue;
    for(uint i=0;i<cellLamps;++i)if(cellTarget[i]<keptTarget[k]||(cellTarget[i]==keptTarget[k]&&i<slot))++rank;
    uint draw=drawOrder[rank];
    if(draw!=regirNone&&drawTarget[draw]>keptTarget[k]) {kept[k]=drawLeaf[draw];keptTarget[k]=drawTarget[draw];rays[k]=0u;}
  }
  barrier();
  for(uint k=0;k<2u;++k) {
    uint slot=me+k*64u;
    if(slot>=cellLamps)continue;
    // The share of its light that arrives, at least a tenth; of the rays at
    // most 256 are remembered, so that changes show.
    uint count=rays[k]>>16,arrived=rays[k]&0xffffu;
    if(count>256u){arrived=arrived*256u/count;count=256u;}
    float seen=max(float(arrived+1u)/float(count+1u),.1);
    uint seenBits=uint(round(seen*255));
    cellLeaf[slot]=kept[k];cellScore[slot]=keptTarget[k]>0?keptTarget[k]*seen:0;
    lists.data[base+cellSlots+slot]=(kept[k]&0xffffffu)|seenBits<<24;
    lists.data[base+2u*cellSlots+slot]=count<<16|arrived;
  }
  barrier();
  // The draws for the lamps outside the list.
  for(uint k=0;k<2u;++k) {
    uint draw=me*2u+k;float chance;
    uint leaf=gridDraw(grid,nodes,center,(float(draw)+lightRandom(state))/float(cellDraws),chance);
    float target=cellWeight(nodes.data[leaf],lo,hi,face);
    for(uint i=0;i<cellLamps;++i)if(cellLeaf[i]==leaf)target=-1;
    drawLeaf[draw]=leaf;drawTarget[draw]=target;drawShare[draw]=target>0&&chance>0?target/chance:0;
  }
  uint outside=fresh?0u:table.data[frame.regirConfig.x*4u+entry],outsideRays=outside>>16,outsideSeen=outside&0xffffu;
  if(outsideRays>256u){outsideSeen=outsideSeen*256u/outsideRays;outsideRays=256u;}
  float seen=max(float(outsideSeen+4u)/float(outsideRays+4u),.1);
  barrier();
  float inside=0,drawnSum=0;
  for(uint i=0;i<cellLamps;++i)inside+=cellScore[i];
  for(uint i=0;i<cellDraws;++i)drawnSum+=drawShare[i];
  // Their part of the picks: by their light as far as the draws show it, and
  // never too small for what one pick may then weigh.
  float rest=drawnSum/float(cellDraws)*seen,part=drawnSum<=0?0:inside<=0?1:clamp(rest/(inside+rest),.02,.5);
  // Whole numbers: the chances add up to one exactly, and no lamp's is lost.
  for(uint k=0;k<2u;++k) {
    uint slot=me+k*64u;
    cellShare[slot]=slot<cellLamps?(cellScore[slot]>0?1u+uint(cellScore[slot]/inside*(1-part)*4194304.):0u)
                                  :(drawnSum>0?1u+uint(part*(4194304./float(cellDrawn))):0u);
  }
  barrier();
  for(uint k=0;k<2u;++k) {
    uint slot=me+k*64u,sum=0u;
    for(uint i=0;i<=slot;++i)sum+=cellShare[i];
    lists.data[base+slot]=sum;
    if(slot<cellLamps)continue;
    float target=(float(slot-cellLamps)+lightRandom(state))/float(cellDrawn)*drawnSum;
    uint draw=regirNone;
    for(uint i=0;i<cellDraws;++i) {
      if(drawShare[i]<=0)continue;
      draw=i;
      if(target<drawShare[i])break;
      target-=drawShare[i];
    }
    bool found=draw!=regirNone;
    lists.data[base+cellSlots+slot]=(found?drawLeaf[draw]&0xffffffu:0xffffffu)|uint(round(seen*255))<<24;
    lists.data[base+2u*cellSlots+slot]=floatBitsToUint(found?drawTarget[draw]*float(cellDraws)/drawnSum:0);
  }
  if(me==0u) {
    table.data[entry*4u+2u]=cell.z|cellListed;
    table.data[frame.regirConfig.x*4u+entry]=outsideRays<<16|outsideSeen;
    atomicAdd(table.data[frame.regirConfig.x*5u+2u],1u);
  }
}
void regirPresample(uint index) {
  if(regirLists()) {
    if(index/64u<frame.regirConfig.x)cellFill(index/64u,index%64u);
    return;
  }
  uint slots=frame.regirConfig.y,entry=index/slots,slot=index%slots;
  if(entry>=frame.regirConfig.x||frame.regirRead==0)return;
  uvec4 cell=RegirCells(frame.regirRead).data[entry];
  if(cell.w==0)return;
  // The cell box plus the lookup jitter (half a cell on every side).
  float size=1/uintBitsToFloat(frame.regirConfig.z);
  vec3 lo=(vec3(ivec3(cell.xyz))-.5)*size,hi=(vec3(ivec3(cell.xyz))+1.5)*size;
  LightNodes nodes=LightNodes(frame.lightNodes);
  uint state=hash(index^hash(frame.config.z^0x70726573u));
  float u=(float(slot)+lightRandom(state))/float(slots),pmf=1;
  uint node=0;
  while(nodes.data[node].links.w>1) {
    uvec4 links=nodes.data[node].links;
    float a=regirWeight(nodes.data[links.x],lo,hi),b=regirWeight(nodes.data[links.y],lo,hi);
    if(a==0&&b==0){pmf=0;break;}
    float p=lightSplit(a,b);
    if(u<p){node=links.x;pmf*=p;u/=p;}else{node=links.y;pmf*=1-p;u=(u-p)/(1-p);}
    u=min(u,.99999994);
  }
  RegirSlots(frame.regirSlots).data[index]=uvec2(pmf>0?node:regirNone,floatBitsToUint(pmf));
}
#endif
