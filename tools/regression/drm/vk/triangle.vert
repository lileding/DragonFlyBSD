#version 450
// At 256x256 the diagonal is x+y=255.5, away from pixel centers.
const vec2 v[] = vec2[](vec2(-1,-1), vec2(0.99609375,-1), vec2(-1,0.99609375));
void main() {
    gl_Position = vec4(v[gl_VertexIndex], 0, 1);
}
