AF4 FsrRcasLoadF(ASU2 p) { return texelFetch(InputTexture, clamp(p, ivec2(0), textureSize(InputTexture, 0) - ivec2(1)), 0); }
void FsrRcasInputF(inout AF1 r, inout AF1 g, inout AF1 b) {}
