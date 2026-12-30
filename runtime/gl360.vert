#version 450
// Vector360: vertex generico p/ os shaders Cocos2d-x/IwGx do Vector.
// location 0 = posicao (vec4), 1 = cor (vec4), 2 = uv (vec2).
layout(location = 0) in vec4 a_position;
layout(location = 1) in vec4 a_color;
layout(location = 2) in vec2 a_uv;
layout(location = 0) out vec4 v_color;
layout(location = 1) out vec2 v_uv;
layout(push_constant) uniform Push { mat4 mvp; } pc;

void main()
{
    vec4 p = pc.mvp * a_position;
    // GL clip z em [-w,w]; Xenos em [0,w].
    p.z = (p.z + p.w) * 0.5;
    gl_Position = p;
    v_color = a_color;
    v_uv = a_uv;
}
