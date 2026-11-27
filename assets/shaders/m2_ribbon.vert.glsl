#version 450

// M2 ribbon emitter and geometry-model particle vertex shader.
// Vertex format: pos(3) + color(3) + encodedAlphaAndFogMode(1) + uv(2) = 9 floats.

layout(set = 0, binding = 0) uniform PerFrame {
    mat4 view;
    mat4 projection;
    mat4 lightSpaceMatrix;
    vec4 lightDir;
    vec4 lightColor;
    vec4 ambientColor;
    vec4 viewPos;
    vec4 fogColor;
    vec4 fogParams;
    vec4 shadowParams;
    vec4 playerPos;
    vec4 playerWake;
    vec4 localLightPosRadius[64];
    vec4 localLightColorIntensity[64];
    ivec4 localLightMeta;
    vec4 volumetricParams;  // x = on, y = near, z = 1 / ln(far / near), w = slices
    mat4 rtViewProj;
    vec4 rtCameraPos;
    vec4 rtParams;
    vec4 specularColor;
    vec4 outdoorFogColor;
    vec4 outdoorFogParams;  // x = start, y = end, z = viewDistance
};

layout(set = 0, binding = 2) uniform sampler3D uFogVolume;

layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aColor;
layout(location = 2) in float aAlpha;
layout(location = 3) in vec2 aUV;

layout(location = 0) out vec3 vColor;
layout(location = 1) out float vAlpha;
layout(location = 2) out vec2 vUV;
layout(location = 3) out float vFogVisibility;
layout(location = 4) out vec3 vFogInscatter;

vec4 fogVolumeAt(vec3 worldPos) {
    vec4 clip = projection * (view * vec4(worldPos, 1.0));
    float depth = max(clip.w, 1e-4);
    vec2 uv = clip.xy / depth * 0.5 + 0.5;
    float slice = log(max(depth, volumetricParams.y) / volumetricParams.y) * volumetricParams.z;
    return textureLod(uFogVolume, vec3(uv, slice - 0.5 / volumetricParams.w), 0.0);
}

void main() {
    vec4 worldPos = vec4(aPos, 1.0);
    vec4 viewPos4 = view * worldPos;
    gl_Position   = projection * viewPos4;

    // Sign of aAlpha carries interiorFog (encodeRibbonAlphaAndFogMode):
    // non-negative values select WMO MFOG (fogColor/fogParams); negative values
    // (-alpha - 1.0) select outdoor Light.dbc fog (outdoorFogColor/outdoorFogParams)
    // and discard past outdoorFogParams.y just like m2.frag.glsl and m2_particle.vert.glsl.
    bool isInteriorFog = (aAlpha >= 0.0);
    float decodedAlpha = isInteriorFog ? aAlpha : (-aAlpha - 1.0);
    vec4 activeFogColor = isInteriorFog ? fogColor : outdoorFogColor;
    vec4 activeFogParams = isInteriorFog ? fogParams : outdoorFogParams;
    float fogDepth = max(-viewPos4.z, 0.0);
    if (!isInteriorFog && outdoorFogParams.z > 0.0 && fogDepth > activeFogParams.y) {
        vFogVisibility = -1.0;
        vFogInscatter = vec3(0.0);
    } else {
        float fogRange = max(activeFogParams.y - activeFogParams.x, 0.001);
        float fogFactor = clamp((activeFogParams.y - fogDepth) / fogRange, 0.0, 1.0);
        float airTransmittance = 1.0;
        vec3 airInscatter = vec3(0.0);
        if (volumetricParams.x > 0.5) {
            vec4 air = fogVolumeAt(aPos);
            airTransmittance = air.a;
            airInscatter = air.rgb;
        }
        vFogVisibility = fogFactor * airTransmittance;
        vFogInscatter = activeFogColor.rgb * ((1.0 - fogFactor) * airTransmittance) + airInscatter;
    }

    vColor = aColor;
    vAlpha = clamp(decodedAlpha, 0.0, 1.0);
    vUV    = aUV;
}
