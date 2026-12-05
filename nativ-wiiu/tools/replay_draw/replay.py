"""replay.py <shader.glsl> <draw.bin>: runs a vertex shader's GLSL -- the one gfx_gx2.c gave CafeGLSL, dumped by
NATIV_GX2_DUMP -- on this PC, as C++, over a draw NATIV_GX2_DUMPDRAW dumped (uniform block, LDST window texture, vertex
records, the USSE interpreter's positions), and prints where the two disagree. Tells a translation bug (the GLSL is wrong
here too) from a Latte/Cemu one (the GLSL is right here, the picture isn't).

Assumes the shapes usse_spirv.c's attribute mode gives: the NSA block of UsseDrawUniforms, one usampler2D (the windows,
uvec4 texels, the dump's first 256), uvec4 inputs a<k>, gl_Position."""
import os, re, struct, subprocess, sys, tempfile

glsl_path, bin_path = sys.argv[1], sys.argv[2]
src = open(glsl_path, encoding='utf-8').read()
body = src[src.index('void main()'):]
glob = src[:src.index('void main()')]

decls = []
for m in re.finditer(r'^(uint|bool|float|int) (_\d+)\[(\d+)\] = \w+\[\]\((.*)\);$', glob, re.M):
    decls.append('    %s %s[%s] = {%s};' % (m.group(1), m.group(2), m.group(3), m.group(4)))
nain = len(re.findall(r'^layout\(location = \d+\) in uvec4', glob, re.M))
samplers = re.findall(r'uniform usampler2D (\w+);', glob)
main = body[body.index('{') + 1: body.rindex('}')]
main = re.sub(r'\b(uint|int|float|bool)\[\]\(', '{', main)

cpp = r'''#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <vector>
#include <algorithm>
typedef uint32_t uint;
struct uvec4 { uint x, y, z, w; };
struct vec4 { float x, y, z, w; vec4() {} vec4(float a, float b, float c, float d) : x(a), y(b), z(c), w(d) {} };
struct ivec2 { int x, y; ivec2(int a, int b) : x(a), y(b) {} };
static inline float uintBitsToFloat(uint u) { float f; memcpy(&f, &u, 4); return f; }
static inline uint floatBitsToUint(float f) { uint u; memcpy(&u, &f, 4); return u; }
static inline float inversesqrt(float f) { return 1.0f / sqrtf(f); }
static inline float min(float a, float b) { return std::min(a, b); }
static inline float max(float a, float b) { return std::max(a, b); }
static inline float clamp(float v, float a, float b) { return std::min(std::max(v, a), b); }
struct NSA { uvec4 _m0[64]; vec4 _m1; uvec4 _m2[8]; uvec4 _m3; uvec4 _m4; uvec4 _m5[16]; uvec4 _m6[4]; };
static NSA nsa; static uint win_tex[4096 * 4]; struct Smp { int dummy; };
''' + ''.join('static Smp %s;\n' % s for s in samplers) + r'''
static uvec4 texelFetch(const Smp &, ivec2 c, int) { uint i = (uint)c.x + (uint)c.y * 4096u; uvec4 r = {0, 0, 0, 0}; if (i < 4096) { r.x = win_tex[4 * i]; r.y = win_tex[4 * i + 1]; r.z = win_tex[4 * i + 2]; r.w = win_tex[4 * i + 3]; } return r; }
''' + ''.join('static uvec4 a%d;\n' % k for k in range(nain)) + ''.join('static vec4 o%d;\n' % k for k in range(16)) + r'''
static vec4 gl_Position;
static void run() {
''' + '\n'.join(decls) + main + r'''
}
static uint bs(uint v) { return __builtin_bswap32(v); }
int main(int argc, char **argv) {
	FILE *f = fopen(argv[1], "rb"); if (!f) return 1;
	uint hdr[6]; fread(hdr, 4, 6, f); for (int i = 0; i < 6; i++) hdr[i] = bs(hdr[i]);
	const uint ubw = hdr[1], nv = hdr[3], wps = hdr[4];
	std::vector<uint> ub(ubw); fread(ub.data(), 4, ubw, f); for (auto &w : ub) w = bs(w);
	memcpy(&nsa, ub.data(), std::min<size_t>(sizeof nsa, ubw * 4));
	std::vector<uint> tex(1024); fread(tex.data(), 4, 1024, f);   /* (texels as the Wii U stored them: host order, big-endian) */
	for (int i = 0; i < 1024; i++) win_tex[i] = bs(tex[i]);   /* (the dump's first 256 texels, all four words) */
	std::vector<uint> rec((size_t)nv * wps); fread(rec.data(), 4, rec.size(), f); for (auto &w : rec) w = bs(w);
	std::vector<uint> cpu((size_t)nv * 4); fread(cpu.data(), 4, cpu.size(), f); for (auto &w : cpu) w = bs(w);
	fclose(f);
	printf("%u vertices, %u words a record; window base %#x len %u word offset %u\n", nv, wps, nsa._m2[0].x, nsa._m2[0].y, nsa._m2[0].z);
	int bad = 0;
	for (uint v = 0; v < nv && v < 256; v++) {
		const uint *r = &rec[(size_t)v * wps];
''' + ''.join('\t\ta%d = { r[%d], r[%d], r[%d], r[%d] };\n' % (k, 4*k, 4*k+1, 4*k+2, 4*k+3) for k in range(nain)) + r'''
		run();
		float c[4]; memcpy(c, &cpu[(size_t)v * 4], 16);
		float g[4] = { gl_Position.x, gl_Position.y, gl_Position.z, gl_Position.w };
		float d = 0; for (int k = 0; k < 4; k++) { float e = fabsf(g[k] - c[k]) / std::max(1.0f, fabsf(c[k])); d = e != e ? 1e30f : std::max(d, e); }
		if (v < 3 || (d > 1e-3f && bad++ < 8)) printf("v%u glsl %g %g %g %g | cpu %g %g %g %g%s\n", v, g[0], g[1], g[2], g[3], c[0], c[1], c[2], c[3], d > 1e-3f ? "  <-- differs" : "");
	}
	printf("%d of %u vertices differ\n", bad, nv);
	return 0;
}
'''
d = tempfile.mkdtemp()
cp, exe = os.path.join(d, 'r.cpp'), os.path.join(d, 'r.exe')
open(cp, 'w').write(cpp)
gxx = os.environ.get('CXX', r'C:\msys64\mingw64\bin\g++.exe')
env = dict(os.environ); env['PATH'] = os.path.dirname(gxx) + os.pathsep + env.get('PATH', '')
r = subprocess.run([gxx, '-O1', '-w', '-o', exe, cp], capture_output=True, text=True, env=env)
if r.returncode: print(r.stderr[:3000]); sys.exit(1)
sys.stdout.write(subprocess.run([exe, bin_path], capture_output=True, text=True, env=env).stdout)
