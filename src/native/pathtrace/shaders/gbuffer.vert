#version 460
#extension GL_EXT_buffer_reference2 : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_control_flow_attributes : require
#include "scene.glsl"
#include "debug.glsl"
layout(push_constant) uniform Draw {
  mat4 model;
  vec2 jitter;
  uint surfaceIndex;
  uint stableDepth;
  vec4 reverseDepth;
  // The pass at the geometry's size (rtx.native.pathtrace.lightingScale;
  // x > 0): its texture footprint's scale and its size, for the frame's.
  vec4 geometry;
} draw;
// The depth pre-pass and the pass that shades at equal depth (recordPrimary).
invariant gl_Position;
layout(location=0) out vec3 position;
layout(location=1) flat out vec3 normal;
layout(location=2) out vec2 uv;
layout(location=3) out vec4 color;
layout(location=4) out vec3 previousPosition;
layout(location=5) flat out float triangleIdentity;
layout(location=6) flat out vec3 tangent;
layout(location=7) flat out vec3 bitangent;
layout(location=8) out vec3 authoredNormal;
// The triangle's world vertices and vertex normals (terminatorLift).
layout(location=9) flat out vec3 corner0;
layout(location=10) flat out vec3 corner1;
layout(location=11) flat out vec3 corner2;
layout(location=12) flat out vec3 cornerNormal0;
layout(location=13) flat out vec3 cornerNormal1;
layout(location=14) flat out vec3 cornerNormal2;
// remixapi_InstanceInfoWoundCutEXT (scene.glsl WoundVertex): w, and h with
// the missing halves (1 where this vertex has no q), interpolated.
layout(location=15) out vec4 woundW;
layout(location=16) out vec3 woundH;
// The triangle in the surface's own index order (SCCR displacement, relief.glsl).
layout(location=17) flat out uint triangleIndex;
void main() {
  Surface s=surfaces[draw.surfaceIndex];
  uint index=s.indices.i[gl_VertexIndex];
  Vertex v=s.vertices.v[index];
  position=(draw.model*vec4(v.position.xyz,1)).xyz;
  uint triangle=uint(gl_VertexIndex)/3*3;
  triangleIndex=uint(gl_VertexIndex)/3;
  triangleIdentity=frame.splitLocal.w==3?debugTriangle(s.debugIdentity,triangle/3):0;
  vec3 a=s.vertices.v[s.indices.i[triangle]].position.xyz;
  vec3 b=s.vertices.v[s.indices.i[triangle+1]].position.xyz;
  vec3 c=s.vertices.v[s.indices.i[triangle+2]].position.xyz;
  // Match ray-hit geometric normals, including mirrored and skinned triangles.
  normal=cross(mat3(draw.model)*(b-a),mat3(draw.model)*(c-a));
  // A single-sided triangle seen from behind is not rasterized: gbuffer.frag's
  // test at each pixel (the same for all of them: they are on its plane), made
  // here once against the camera's position. All three vertices decide alike,
  // and the triangle lies at one point. The G-buffer's SOLID fragments rely on
  // this alone. The position is where the inverse camera takes clip space's
  // x = y = w = 0; it is not taken through a corner's projection, which loses
  // the sign for large triangles whose corner lies just in front of the eye
  // and far off screen (floors running under the camera vanished). A camera
  // without a finite position (orthographic) looks along its axis instead.
  if((s.state.w&4u)==0u) {
    vec3 a0=(draw.model*vec4(a,1)).xyz;
    vec4 eye=frame.inverseCamera*vec4(0,0,1,0);
    vec3 view;
    if(abs(eye.w)>1e-20)view=a0-eye.xyz/eye.w;
    else {
      vec4 near=frame.inverseCamera*vec4(0,0,0,1),far=frame.inverseCamera*vec4(0,0,1,1);
      view=far.xyz/far.w-near.xyz/near.w;
    }
    if(dot(normal,view)<=0) {
      // (Every output the fragment stage declares, for the compiler.)
      position=previousPosition=tangent=bitangent=authoredNormal=vec3(0);
      corner0=corner1=corner2=cornerNormal0=cornerNormal1=cornerNormal2=woundH=vec3(0);
      uv=vec2(0);color=woundW=vec4(0);triangleIdentity=0;
      gl_Position=vec4(0,0,-1,1);
      return;
    }
  }
  mat3 normalMatrix=transpose(inverse(mat3(draw.model)));
  authoredNormal=normalMatrix*vertexNormal(v);
  corner0=(draw.model*vec4(a,1)).xyz;corner1=(draw.model*vec4(b,1)).xyz;corner2=(draw.model*vec4(c,1)).xyz;
  cornerNormal0=normalize(normalMatrix*vertexNormal(s.vertices.v[s.indices.i[triangle]]));
  cornerNormal1=normalize(normalMatrix*vertexNormal(s.vertices.v[s.indices.i[triangle+1]]));
  cornerNormal2=normalize(normalMatrix*vertexNormal(s.vertices.v[s.indices.i[triangle+2]]));
  vec2 ua=s.vertices.v[s.indices.i[triangle]].uv.xy;
  vec2 ub=s.vertices.v[s.indices.i[triangle+1]].uv.xy;
  vec2 uc=s.vertices.v[s.indices.i[triangle+2]].uv.xy;
  mat3 basis=materialBasis(normalize(normal),mat3(draw.model)*(b-a),mat3(draw.model)*(c-a),ub-ua,uc-ua);
  tangent=basis[0];bitangent=basis[1];
  uv=v.uv.xy;color=v.color;previousPosition=position;
  woundW=vec4(0);woundH=vec3(1,0,0);
  if(s.textureState.y!=0u) {
    WoundVertex w=WoundVertices(frame.woundVertices).v[surfaces[s.textureState.y].textureState.w+index];
    woundW=w.w;woundH=vec3(w.h,float(w.missing&1u),float((w.missing>>1)&1u));
  }
  if(s.previousVertices!=0) {
    Vertices previous=Vertices(s.previousVertices);
    previousPosition=(s.previousModel*vec4(previous.v[index].position.xyz,1)).xyz+
                     mat3(s.previousModel)*textureShift(s,b-a,c-a,ub-ua,uc-ua);
  }
  gl_Position=frame.camera*vec4(position,1);
  gl_Position.z=dot(draw.reverseDepth,vec4(position,1));
  // A view model (stableDepth bit 1) is drawn on a cleared depth buffer after
  // the scene: ordered by its own depth only (reverse, 1e-3/w: nearer is
  // larger), and seen nearer than the world camera's near plane.
  if((draw.stableDepth&2u)!=0u)gl_Position.z=1e-3;
  gl_Position.xy-=2*draw.jitter/(draw.geometry.x>0?draw.geometry.yz:vec2(frame.target.xy))*gl_Position.w;
}
