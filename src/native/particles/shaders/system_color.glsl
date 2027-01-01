// A particle's colour multiplies its picture before the texel is decoded, unless
// the picture's format is sRGB, which decodes it first (RTX Remix's rule, which
// hosts write their colours for). So the colours are linear with an sRGB picture
// (`linear`) and display-encoded (gamma 2.2) with any other. (Plain enough for
// tests/scene/particles.cpp to compile it as C++.)
vec3 systemLinear(vec3 color, bool linear) { return linear ? color : pow(color, vec3(2.2)); }
vec3 systemEncoded(vec3 color, bool linear) { return linear ? pow(color, vec3(1.0 / 2.2)) : color; }
