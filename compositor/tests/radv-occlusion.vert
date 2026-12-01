#version 450

layout(push_constant) uniform Draw {
    float depth;
} draw;

void main()
{
    const vec2 xy[3] = vec2[3](vec2(-1, -1), vec2(3, -1), vec2(-1, 3));
    gl_Position = vec4(xy[gl_VertexIndex], draw.depth, 1);
}
