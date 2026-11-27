#version 450

// M2 ribbon emitter, SpellChainEffects beam, and weapon-trail fragment shader.
// Matches m2_particle.frag.glsl M2Blend + fog semantics across M2Blend 0..6 and
// SpellChainEffects ModAdd (7).

layout(set = 1, binding = 0) uniform sampler2D uTexture;

layout(push_constant) uniform Push {
    int blendMode;  // 0 opaque, 1 alpha key, 2 alpha, 3 no-alpha add, 4 add, 5 mod, 6 mod2x, 7 chain mod-add
} push;

layout(location = 0) in vec3 vColor;
layout(location = 1) in float vAlpha;
layout(location = 2) in vec2 vUV;
layout(location = 3) in float vFogVisibility;
layout(location = 4) in vec3 vFogInscatter;

layout(location = 0) out vec4 outColor;

void main() {
    if (vFogVisibility < 0.0) discard;
    vec4 tex = texture(uTexture, vUV);

    if (push.blendMode == 1 && tex.a < 224.0 / 255.0) discard;
    if (push.blendMode == 0 || push.blendMode == 1 || push.blendMode == 3) tex.a = 1.0;

    float baseAlpha = tex.a * vAlpha;
    float foggedAlpha = baseAlpha * vFogVisibility;
    vec3 rgb = tex.rgb * vColor;

    if (push.blendMode == 5) {
        // Mod (DST_COLOR, ZERO): fade toward neutral white (1.0) so fogged/transparent
        // ribbons leave the background unchanged instead of multiplying by black.
        if (foggedAlpha < 0.001) discard;
        outColor = vec4(mix(vec3(1.0), rgb, foggedAlpha), 1.0);
    } else if (push.blendMode == 6) {
        // Mod2x (DST_COLOR, SRC_COLOR): neutral is mid-grey (0.5).
        if (foggedAlpha < 0.001) discard;
        outColor = vec4(mix(vec3(0.5), rgb, foggedAlpha), 1.0);
    } else if (push.blendMode == 7) {
        // SpellChainEffects ModAdd (DST_COLOR, ONE): vColor already carries
        // strip.color * vertAlpha; attenuate by texture alpha and fog visibility.
        if (foggedAlpha < 0.001) discard;
        outColor = vec4(rgb * (tex.a * vFogVisibility), foggedAlpha);
    } else if (push.blendMode == 3 || push.blendMode == 4) {
        // Additive ribbons bind (SRC_ALPHA, ONE): attenuate toward black by fog visibility.
        if (foggedAlpha < 0.001) discard;
        outColor = vec4(rgb, foggedAlpha);
    } else {
        // Opaque / AlphaKey / Alpha (M2Blend 0, 1, 2): fog RGB toward the active
        // interior/outdoor fog color while keeping authored coverage baseAlpha.
        if (baseAlpha < 0.004) discard;
        outColor = vec4(rgb * vFogVisibility + vFogInscatter, baseAlpha);
    }
}
