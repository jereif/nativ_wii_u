/* shaders_glsl.c (2026-12-05): gfx_gx2.c's SPIR-V -> GLSL step, in a file of its own so it can live in nativ_shaders.rpl
 * (shaders_rpl.c) instead of the game's RPX, whose code must stay under 32 MiB */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <spirv_cross_c.h>
#include <spirv.h>

/* SPIR-V -> GLSL, every resource named for the lookup after CafeGLSL; 0 on failure (the error to stderr) */
char *ns_to_glsl(const uint32_t *words, uint32_t nwords) {
	spvc_context ctx = 0; spvc_parsed_ir ir = 0; spvc_compiler comp = 0; spvc_compiler_options opt = 0; spvc_resources res = 0;
	char *out = 0; const char *src = 0;
	if (spvc_context_create(&ctx) != SPVC_SUCCESS) return 0;
	if (spvc_context_parse_spirv(ctx, words, nwords, &ir) != SPVC_SUCCESS) goto done;
	if (spvc_context_create_compiler(ctx, SPVC_BACKEND_GLSL, ir, SPVC_CAPTURE_MODE_TAKE_OWNERSHIP, &comp) != SPVC_SUCCESS) goto done;
	spvc_compiler_create_compiler_options(comp, &opt);
	spvc_compiler_options_set_uint(opt, SPVC_COMPILER_OPTION_GLSL_VERSION, 450);
	spvc_compiler_options_set_bool(opt, SPVC_COMPILER_OPTION_GLSL_ES, SPVC_FALSE);
	spvc_compiler_options_set_bool(opt, SPVC_COMPILER_OPTION_GLSL_VULKAN_SEMANTICS, SPVC_FALSE);
	spvc_compiler_install_compiler_options(comp, opt);
	if (spvc_compiler_create_shader_resources(comp, &res) == SPVC_SUCCESS) {
		const spvc_reflected_resource *list; size_t n; char nm[32];
		if (spvc_resources_get_resource_list_for_type(res, SPVC_RESOURCE_TYPE_UNIFORM_BUFFER, &list, &n) == SPVC_SUCCESS)
			for (size_t i = 0; i < n; i++) {
				unsigned set = spvc_compiler_get_decoration(comp, list[i].id, SpvDecorationDescriptorSet), b = spvc_compiler_get_decoration(comp, list[i].id, SpvDecorationBinding);
				const int win = set == 0 && b == 1;
				spvc_compiler_set_name(comp, list[i].base_type_id, win ? "NWIN" : "NSA");
				spvc_compiler_set_name(comp, list[i].id, win ? "nwin" : "nsa");
			}
		if (spvc_resources_get_resource_list_for_type(res, SPVC_RESOURCE_TYPE_SAMPLED_IMAGE, &list, &n) == SPVC_SUCCESS)
			for (size_t i = 0; i < n; i++) { snprintf(nm, sizeof nm, "NS%u", spvc_compiler_get_decoration(comp, list[i].id, SpvDecorationBinding)); spvc_compiler_set_name(comp, list[i].id, nm); }
		if (spvc_resources_get_resource_list_for_type(res, SPVC_RESOURCE_TYPE_STAGE_INPUT, &list, &n) == SPVC_SUCCESS)
			for (size_t i = 0; i < n; i++) { snprintf(nm, sizeof nm, "a%u", spvc_compiler_get_decoration(comp, list[i].id, SpvDecorationLocation)); spvc_compiler_set_name(comp, list[i].id, nm); }
		if (spvc_resources_get_resource_list_for_type(res, SPVC_RESOURCE_TYPE_STAGE_OUTPUT, &list, &n) == SPVC_SUCCESS)
			for (size_t i = 0; i < n; i++) { snprintf(nm, sizeof nm, "o%u", spvc_compiler_get_decoration(comp, list[i].id, SpvDecorationLocation)); spvc_compiler_set_name(comp, list[i].id, nm); }
	}
	if (spvc_compiler_compile(comp, &src) == SPVC_SUCCESS && src) out = strdup(src);
done:
	if (!out) fprintf(stderr, "gx2: SPIRV-Cross: %s\n", spvc_context_get_last_error_string(ctx));
	spvc_context_destroy(ctx);
	return out;
}
