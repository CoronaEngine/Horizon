#version 450

// Face colour from the interpolated uv: every cube face carries its index in
// uv.x and its local coordinate in uv.y.
vec3 faceTint(vec2 uv) {
    return vec3(uv.x, uv.y, 1.0 - uv.x);
}
