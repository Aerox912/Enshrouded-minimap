#version 450

layout(location = 0) in vec2 inUV;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform sampler2D shapeMask;

layout(push_constant, std430) uniform EffectParameters
{
    vec4 drawRect;
    vec4 sourceRect;
    vec4 clip;
    vec4 shape;
    vec4 color;
    vec4 targetEncoding;
} params;

float srgbToLinear(float value)
{
    return value <= 0.04045 ? value / 12.92 : pow((value + 0.055) / 1.055, 2.4);
}

float linearToPq(float nits)
{
    const float m1 = 2610.0 / 16384.0;
    const float m2 = 2523.0 / 32.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = 2413.0 / 128.0;
    const float c3 = 2392.0 / 128.0;
    float p = pow(clamp(nits / 10000.0, 0.0, 1.0), m1);
    return pow((c1 + c2 * p) / (1.0 + c3 * p), m2);
}

vec3 encodeTarget(vec3 srgbColor)
{
    if (params.targetEncoding.x < 0.5)
        return srgbColor;

    vec3 linearColor = vec3(srgbToLinear(srgbColor.r), srgbToLinear(srgbColor.g),
        srgbToLinear(srgbColor.b));
    if (params.targetEncoding.x < 1.5)
        return linearColor * (max(params.targetEncoding.y, 0.0) /
            max(params.targetEncoding.z, 0.0001));

    vec3 linearRec2020 = vec3(
        dot(linearColor, vec3(0.627404, 0.329283, 0.043313)),
        dot(linearColor, vec3(0.069097, 0.919540, 0.011362)),
        dot(linearColor, vec3(0.016391, 0.088013, 0.895595)));
    vec3 nits = min(max(linearRec2020, vec3(0.0)) * max(params.targetEncoding.y, 0.0),
        vec3(max(params.targetEncoding.w, 0.0)));
    return vec3(linearToPq(nits.r), linearToPq(nits.g), linearToPq(nits.b));
}

bool insideClip(vec2 pixel)
{
    if (params.clip.z <= 0.0)
        return true;
    vec2 delta = abs(pixel - params.clip.xy);
    if (params.clip.w > 0.5)
        return max(delta.x, delta.y) <= params.clip.z;
    return dot(delta, delta) <= params.clip.z * params.clip.z;
}

vec2 rotatedMaskUv(vec2 localPosition)
{
    float cosine = cos(params.shape.w);
    float sine = sin(params.shape.w);
    vec2 unrotated = vec2(cosine * localPosition.x + sine * localPosition.y,
        -sine * localPosition.x + cosine * localPosition.y);
    float extent = max(params.shape.y, 0.0001);
    return unrotated / extent + vec2(0.5);
}

float maskAt(vec2 localPosition)
{
    vec2 uv = rotatedMaskUv(localPosition);
    if (any(lessThan(uv, vec2(0.0))) || any(greaterThanEqual(uv, vec2(1.0))))
        return 0.0;
    ivec2 dimensions = textureSize(shapeMask, 0);
    ivec2 texel = clamp(ivec2(uv * vec2(dimensions)), ivec2(0), dimensions - ivec2(1));
    return texelFetch(shapeMask, texel, 0).a;
}

void main()
{
    vec2 pixel = params.drawRect.xy + inUV * params.drawRect.zw;
    if (!insideClip(pixel))
    {
        outColor = vec4(0.0);
        return;
    }

    vec2 localPosition = pixel - params.sourceRect.xy - params.sourceRect.zw * 0.5;
    float effectKind = params.shape.x;
    float haloRadius = max(params.shape.z, 0.0001);
    float coverage = 0.0;

    if (effectKind < 1.5)
    {
        coverage = maskAt(localPosition) * 0.35;
        const float Tau = 6.28318530717958647692;
        for (int ring = 1; ring <= 4; ++ring)
        {
            float distance = haloRadius * float(ring) * 0.25;
            float falloff = 1.0 - distance / haloRadius;
            for (int direction = 0; direction < 8; ++direction)
            {
                float angle = Tau * float(direction) / 8.0;
                vec2 offset = vec2(cos(angle), sin(angle)) * distance;
                coverage = max(coverage, maskAt(localPosition + offset) * falloff);
            }
        }
    }
    else
    {
        float distance;
        if (effectKind < 2.5)
            distance = (abs(localPosition.x) + abs(localPosition.y) - params.shape.y) * 0.7071067811865476;
        else
            distance = length(localPosition) - params.shape.y;
        coverage = 1.0 - smoothstep(0.0, haloRadius, max(distance, 0.0));
    }

    float alpha = clamp(coverage, 0.0, 1.0) * clamp(params.color.a, 0.0, 1.0);
    if (alpha <= 0.0)
    {
        outColor = vec4(0.0);
        return;
    }
    outColor = vec4(encodeTarget(clamp(params.color.rgb, vec3(0.0), vec3(1.0))), alpha);
}
