#version 450
// Textures\ShadowBlob.blp projected straight down over the unit's GeoBox
// rectangle and multiplied onto what is already drawn there.
//
// Height attenuation (TBC 2.4.3 D3DTOP_ADD): as the unit rises above the
// receiving surface, an additive offset clamp((h / boxHeight - 0.60) * 4.0, 0, 1)
// is added to the ShadowBlob texel and clamped to [0, 1] before distance fog
// and unit opacity blend it toward 1.0 (identity white).
layout(set = 1, binding = 0) uniform sampler2D blobTexture;
layout(push_constant) uniform Push {
    mat4 model;
    vec4 centreAxis;
    vec4 halfAndZ;
    vec4 cameraFog;
    vec4 fog;
} push;
layout(location = 0) in vec3 worldPos;
layout(location = 0) out vec4 outColor;
void main() {
    vec2 forward = push.centreAxis.zw;
    vec2 left = vec2(-forward.y, forward.x);
    vec2 d = worldPos.xy - push.centreAxis.xy;
    vec2 uv = vec2(0.5 + dot(d, forward) / (2.0 * push.halfAndZ.x),
                   0.5 + dot(d, left) / (2.0 * push.halfAndZ.y));
    if (any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0))) ||
        worldPos.z < push.halfAndZ.z || worldPos.z > push.halfAndZ.w) discard;
    float dist = length(push.cameraFog.xyz - worldPos);
    float fogVisibility = clamp((push.fog.y - dist) / max(push.fog.y - push.fog.x, 0.001), 0.0, 1.0);
    float heightAboveFloor = max(0.0, push.cameraFog.w - worldPos.z);
    float fadeOffset = clamp((heightAboveFloor / max(push.fog.z, 0.001) - 0.60) * 4.0, 0.0, 1.0);
    vec3 heightShade = clamp(texture(blobTexture, uv).rgb + vec3(fadeOffset), 0.0, 1.0);
    float visibility = fogVisibility * clamp(push.fog.w, 0.0, 1.0);
    vec3 shade = mix(vec3(1.0), heightShade, visibility);
    if (all(greaterThanEqual(shade, vec3(1.0)))) discard;
    outColor = vec4(shade, 1.0);
}
