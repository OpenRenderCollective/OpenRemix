// Previous-frame world-cell feedback changes only the proposal. Every selected
// light gets a fresh visibility ray and the complete mixture PDF. The read bank
// stays immutable during the frame, including across all samples at a pixel.
layout(buffer_reference,std430,buffer_reference_align=16) buffer LightGuideCache { uvec4 data[]; };
float lightSplit(float a,float b) {
  float scale=max(a,b);
  return a==0?0:b==0?1:clamp((a/scale)/(a/scale+b/scale),1e-6,1-1e-6);
}
uint lightGuideFace(vec3 n) {
  vec3 a=abs(n);
  uint axis=a.x>a.y?(a.x>a.z?0u:2u):(a.y>a.z?1u:2u);
  return axis*2u+(n[axis]>0?1u:0u);
}
uint lightGuideCellKey(vec3 cell,uint face) {
  // Canonicalize signed zero before hashing integer-valued float coordinates.
  uvec3 bits=mix(floatBitsToUint(cell),uvec3(0),equal(cell,vec3(0)));
  return max(1u,hash(hash(bits.x)^hash(bits.y+0x9e3779b9u)^hash(bits.z+face*0x85ebca6bu)));
}
// Cells per world unit (localGuideCellSize meters over sceneScale; 2 m by default).
float lightGuideScale() { return frame.lightGuideConfig.z!=0?uintBitsToFloat(frame.lightGuideConfig.z):.5; }
uint lightGuideKey(Hit hit) {
  // Grid-aligned walls sit exactly on cell boundaries. Interpolation and
  // intersection rounding can place the same plane on either side, changing
  // a whole wall's proposal under camera motion. Use the same surface-safe
  // position as the visibility ray for the guide lookup only; physical light
  // evaluation and its PDF still use the original hit position.
  return lightGuideCellKey(floor(offsetRay(hit.p,hit.n)*lightGuideScale()),lightGuideFace(hit.n));
}
uint lightGuideQueryKey(Hit hit,uint state) {
  uint face=lightGuideFace(hit.n),axis=face/2;
  vec3 grid=offsetRay(hit.p,hit.n)*lightGuideScale(),cell=floor(grid);
  // Point lookup changes the entire proposal at two-block cell boundaries.
  // Different proposal variances become colored patches after tonemapping
  // and temporal clipping, even though their linear expectations agree.
  // Stochastically interpolate neighboring cell centers in the tangent plane.
  // Keep the normal-axis layer exact; never interpolate across parallel layers.
  // This random dimension is independent of light selection and transport.
  uint lookupState=hash(state^0xb5297a4du);
  for(uint i=1;i<=2;++i) {
    uint tangent=(axis+i)%3;
    float coordinate=grid[tangent]-.5;
    cell[tangent]=floor(coordinate)+float(lightRandom(lookupState)<fract(coordinate));
  }
  return lightGuideCellKey(cell,face);
}
// Position of a node's first leaf in leaf order. Subtree nodes are not
// contiguous in node order, but their leaves are contiguous in leaf order:
// a leaf is under node n iff its rank is in [lightRank(n), +leaf count).
uint lightRank(LightNodes nodes,uint index) {
  uvec4 links=nodes.data[index].links;
  return links.w==1?links.x:links.z;
}
bool lightInSubtree(LightNodes nodes,uint leaf,uint root) {
  uint rank=lightRank(nodes,leaf),first=lightRank(nodes,root);
  return rank>=first&&rank-first<nodes.data[root].links.w;
}
// A stored leaf (node index + 1; 0 none) of the read bank in this frame's
// tree: after a rebuild, through its leaf remap behind the bank's slots.
uint guideLeaf(uint stored) {
  uint count=frame.lightGuideConfig.w;
  if(count==0u||stored==0u)return stored;
  uint old=stored-1u;
  return old<count?LightGuideCache(frame.lightGuideRead).data[frame.lightGuideConfig.x+1u+old/4u][old%4u]:0u;
}
// A cell's lights: the four best seen, each leaf in the place its index hashes
// to, so a light keeps its place while it is seen and never displaces one in
// another. A single best light changed from frame to frame wherever several
// were near equal or seen by few of the cell's trainers, and with it the
// noise of the whole cell at once: a denoiser took that for flickering light
// (shadows above all, where most samples are guided).
// A slot is two uvec4: key, base draws, their visibility (of 255), unused; and
// per place the light's score << 20 | leaf + 1.
layout(buffer_reference,std430,buffer_reference_align=4) buffer LightGuideWords { uint data[]; };
uint lightGuideSlot(uint key) { return (key&(frame.lightGuideConfig.x/2u-1u))*2u; }
uint lightGuidePlace(uint leaf) { return hash(leaf^0x6c656166u)&3u; }
// Takes the key's slot of the write bank, bringing what the read bank knows of
// the cell: false when another cell has it (a collision loses guidance, never
// energy). Through atomics: others may already be adding to the slot.
bool lightGuideClaim(uint key) {
  LightGuideCache next=LightGuideCache(frame.lightGuideWrite);
  uint slot=lightGuideSlot(key),owner=atomicCompSwap(next.data[slot].x,0u,key);
  if(owner!=0u)return owner==key;
  if(frame.lightGuideRead==0)return true;
  LightGuideCache read=LightGuideCache(frame.lightGuideRead);
  uvec4 previous=read.data[slot];
  if(previous.x!=key)return true;
  // A bounded amount of evidence: with one frame's base draws alone, enabling
  // the guide removes most of them and can disable it on the next frame.
  uint retained=min(previous.y,256u);
  atomicAdd(next.data[slot].y,retained);
  atomicAdd(next.data[slot].z,previous.y>0u?uint(round(float(previous.z)*float(retained)/float(previous.y))):0u);
  // Scores decay (an eighth of an octave every fourth frame, not all cells at
  // once), so that newly visible lights take over from ones no longer seen;
  // cached visibility never substitutes for a shadow ray.
  uvec4 lights=read.data[slot+1u];
  uint decay=((frame.config.z+(key>>16))&3u)==0u?1u:0u;
  LightGuideWords words=LightGuideWords(frame.lightGuideWrite);
  for(uint k=0;k<4u;++k) {
    uint score=lights[k]>>20,leaf=guideLeaf(lights[k]&0xfffffu);
    if(leaf!=0u&&score>decay)atomicMax(words.data[(slot+1u)*4u+lightGuidePlace(leaf-1u)],((score-decay)<<20)|leaf);
  }
  return true;
}
// The cell's usable lights and the share of its guided samples each has (the
// last lightGuideProposal's).
uvec4 lightGuideLeaves=uvec4(0xffffffffu);vec4 lightGuideShares=vec4(0);
float lightGuideShare(uint leaf) { return dot(lightGuideShares,vec4(equal(lightGuideLeaves,uvec4(leaf)))); }
// The probability of a guided sample, and the light (preferred) this pixel's
// guided samples take: chosen by share, anew per pixel and frame.
float lightGuideProposal(LightNodes nodes,Hit hit,uint state,out uint preferred,bool resampled) {
  preferred=0;lightGuideLeaves=uvec4(0xffffffffu);lightGuideShares=vec4(0);
  if(frame.lightGuideRead==0)return 0;
  uint key=lightGuideQueryKey(hit,state),slot=lightGuideSlot(key);
  LightGuideCache read=LightGuideCache(frame.lightGuideRead);
  uvec4 previous=read.data[slot];
  if(previous.x!=key)return 0;
  // A cell looked up is kept, whether or not one of its few trainers falls in
  // it this frame.
  if(LightGuideCache(frame.lightGuideWrite).data[slot].x==0u)lightGuideClaim(key);
  if(previous.y<4u)return 0;
  float blocked=clamp(1-float(previous.z)/(255*float(previous.y)),0,1);
  // RIS winner visibility is a heuristic for whether guiding is useful, not
  // an estimate of base occlusion. Avoid concentrating proposals in fully
  // visible scenes, where whole-tree stratification already has low variance.
  float mixWeight=.75*(resampled?smoothstep(.02,.2,blocked):blocked)*min(float(previous.y)/32.,1.);
  if(mixWeight<.05)return 0;
  uvec4 lights=read.data[slot+1u];
  float total=0;
  for(uint k=0;k<4u;++k) {
    uint leaf=guideLeaf(lights[k]&0xfffffu)-1u;
    if(leaf>=frame.lightGuideConfig.y||nodes.data[leaf].links.w!=1||nodeWeight(nodes,leaf,hit.p,hit.n)<=0)continue;
    // The root of the contribution: a light strong somewhere in the cell does
    // not take every sample where it is shadowed.
    float weight=sqrt(uintBitsToFloat(min(lights[k]>>20,0x7f7u)<<20));
    lightGuideLeaves[k]=leaf;lightGuideShares[k]=weight;total+=weight;
  }
  if(!(total>0))return 0;
  lightGuideShares/=total;
  uint pickState=hash(state^0x7069636bu);
  float u=lightRandom(pickState);
  bool picked=false;
  for(uint k=0;k<4u&&!picked;++k) {
    if(lightGuideShares[k]<=0)continue;
    preferred=lightGuideLeaves[k];
    picked=u<lightGuideShares[k];
    u-=lightGuideShares[k];
  }
  return mixWeight;
}
float lightBasePdf(LightNodes nodes,Hit hit,uint preferred) {
  // Descend toward the cached leaf by leaf rank (lightRank); no emitter path
  // or parent buffer is needed to evaluate its base PDF.
  // The walk's weights (lightWalkPairFrom), a level one round of loads: the
  // children's records bring their links, and so the next level's.
  bool table=visibilityTableApplies(nodes,hit.p,hit.n);
  uint index=0,rank=lightRank(nodes,preferred);float pdf=1;
  uvec4 links=nodes.data[0].links;
  for(uint guard=0;guard<64u&&links.w>1;++guard) {
    LightNode x=nodes.data[links.x],y=nodes.data[links.y];
    float a=lightNodeVisibility(nodes,links.x,table)*lightWeight(x,hit.p,hit.n);
    float b=lightNodeVisibility(nodes,links.y,table)*lightWeight(y,hit.p,hit.n);
    if(a==0&&b==0)return 0;
    float split=lightSplit(a,b);
    bool right=rank>=(y.links.w==1?y.links.x:y.links.z);
    pdf*=right?1-split:split;
    index=right?links.y:links.x;
    links=right?y.links:x.links;
  }
  return index==preferred?pdf:0;
}
void trainLightGuide(uint key,uint leaf,bool guided,vec3 visibility,vec3 physical,bool resampled) {
  LightGuideCache next=LightGuideCache(frame.lightGuideWrite);
  uint capacity=frame.lightGuideConfig.x;
  float visible=clamp(dot(visibility,vec3(.2126,.7152,.0722)),0,1);
  atomicAdd(next.data[capacity].x,1u);
  if(guided)atomicAdd(next.data[capacity].y,1u);
  if(visible>0)atomicAdd(next.data[capacity].z,1u);
  if(!lightGuideClaim(key))return;
  uint slot=lightGuideSlot(key);
  // Ordinary guiding estimates the blocked fraction only from base draws.
  // RIS instead counts winner observations for confidence; its bounded mixture
  // never interprets these visibility counts as base-distribution evidence.
  if(!guided||resampled) {
    atomicAdd(next.data[slot].y,1u);
    atomicAdd(next.data[slot].z,uint(round(visible*255)));
  }
  float contribution=dot(physical*visibility,vec3(.2126,.7152,.0722));
  if(contribution>0) {
    uint score=min(floatBitsToUint(contribution)>>20,0x7f7u);
    atomicMax(LightGuideWords(frame.lightGuideWrite).data[(slot+1u)*4u+lightGuidePlace(leaf)],(score<<20)|(leaf+1u));
  }
}
