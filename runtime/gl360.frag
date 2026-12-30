#version 450
// Vector360: fragment generico; o modo reproduz as variantes de shader
// que o Vector realmente usa (Cocos2d-x + IwGx, inventariadas das
// strings do Vector.s3e e do boot no host):
//  0 tex*cor            1 branco->cor, resto tex   2 circulo (length)
//  3 mascara (2 tex)    4 tex*u_color              5 alpha-test
//  6 A8 (cor.rgb, cor.a*tex.a)                     7 so tex
//  8 so cor
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_tex0;
layout(set = 0, binding = 1) uniform sampler2D u_tex1;
layout(push_constant) uniform Push {
    vec4 u_color;
    vec4 params; // x=modo, y=CC_alpha_value, z=premultiplicar cor, w=livre
} pc;

void main()
{
    vec4 color = v_color;
    if (pc.params.z > 0.5)
        color = vec4(color.rgb * color.a, color.a);
    int mode = int(pc.params.x + 0.5);
    vec2 uv = v_uv;
    if (pc.params.w > 0.5)
        uv.y = 1.0 - uv.y; // textura vinda de FBO (resolve inverte linhas)
    vec4 tex = texture(u_tex0, uv);
    vec4 outc;
    if (mode == 1) {
        outc = (tex.rgb == vec3(1.0)) ? color : tex;
    } else if (mode == 2) {
        outc = color * step(0.0, 1.0 - length(v_uv));
    } else if (mode == 3) {
        vec4 mask = texture(u_tex1, uv);
        outc = color * vec4(tex.rgb, mask.a * tex.a);
    } else if (mode == 4) {
        outc = tex * pc.u_color;
    } else if (mode == 5) {
        if (tex.a <= pc.params.y)
            discard;
        outc = tex * color;
    } else if (mode == 6) {
        outc = vec4(color.rgb, color.a * tex.a);
    } else if (mode == 7) {
        outc = tex;
    } else if (mode == 8) {
        outc = color;
    } else {
        outc = tex * color;
    }
    o_color = outc;
}
