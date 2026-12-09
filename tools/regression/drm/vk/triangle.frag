#version 450
layout(push_constant) uniform Params { uint seed; };
layout(location=0) out vec4 color;
void main() {
    color = (seed & 1u) == 0u ? vec4(1,0,0,1) : vec4(0,1,0,1);
}
