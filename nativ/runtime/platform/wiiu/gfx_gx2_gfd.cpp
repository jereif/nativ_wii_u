// gfx_gx2.c's shader cache writer: CafeGLSL's GFD (.gsh) writer is C++ (cafeglsl/gfd.h); this is its C door.
// The cache is read back with wut's own GFD functions (gfd.h), as any Wii U title reads its shipped .gsh files.
#include <cafeglsl/gfd.h>
#include <cstdio>

extern "C" int gx2_write_gsh(const GX2VertexShader *vs, const GX2PixelShader *ps, const char *path) {
	try {
		GFDFile f;
		if (vs) f.vertexShaders.push_back(vs);
		if (ps) f.pixelShaders.push_back(ps);
		return WriteGFD(f, path) ? 1 : 0;
	} catch (...) {
		return 0;
	}
}
