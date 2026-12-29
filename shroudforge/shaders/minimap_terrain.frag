#version 450

layout(location = 0) in vec2 inUV;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform sampler2D worldMapTexture;
layout(set = 0, binding = 1) uniform sampler2D fogTexture;

layout(push_constant, std430) uniform TerrainParameters
{
    vec4 drawRect;
    vec4 centerRadiusStep;
    vec4 worldHeading;
    vec4 style;
    vec4 fogWorldGrid;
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

float sampleFog(ivec2 pixel, int columns, int rows)
{
    ivec2 extent = ivec2(columns * 32, rows * 32);
    ivec2 bounded = clamp(pixel, ivec2(0), extent - ivec2(1));
    // ConvertFog uploads the native tiles into a geographic 2D texture.
    return texelFetch(fogTexture, bounded, 0).r;
}

float bilinearFog(vec2 worldPosition, int columns, int rows)
{
    if (worldPosition.x < 0.0 || worldPosition.y < 0.0 ||
        worldPosition.x > params.fogWorldGrid.x || worldPosition.y > params.fogWorldGrid.y)
        return 0.0;

    ivec2 extent = ivec2(columns * 32, rows * 32);
    vec2 pixel = clamp(vec2(worldPosition.x * 0.125 - 0.5,
        (params.fogWorldGrid.y - worldPosition.y) * 0.125 - 0.5),
        vec2(0.0), vec2(extent - ivec2(1)));
    ivec2 p0 = ivec2(floor(pixel));
    ivec2 p1 = min(p0 + ivec2(1), extent - ivec2(1));
    vec2 t = pixel - vec2(p0);
    float top = mix(sampleFog(ivec2(p0.x, p0.y), columns, rows),
        sampleFog(ivec2(p1.x, p0.y), columns, rows), t.x);
    float bottom = mix(sampleFog(ivec2(p0.x, p1.y), columns, rows),
        sampleFog(ivec2(p1.x, p1.y), columns, rows), t.x);
    return mix(top, bottom, t.y);
}

vec3 sampleWorldMap(vec2 worldPosition)
{
    ivec2 extent = textureSize(worldMapTexture, 0);
    vec2 texel = clamp(vec2(worldPosition.x / params.style.w,
        1.0 - worldPosition.y / params.style.w), vec2(0.0), vec2(1.0)) *
        vec2(max(extent - ivec2(1), ivec2(0)));
    ivec2 p0 = ivec2(floor(texel));
    ivec2 p1 = min(p0 + ivec2(1), extent - ivec2(1));
    vec2 t = texel - vec2(p0);
    vec3 top = mix(texelFetch(worldMapTexture, ivec2(p0.x, p0.y), 0).rgb,
        texelFetch(worldMapTexture, ivec2(p1.x, p0.y), 0).rgb, t.x);
    vec3 bottom = mix(texelFetch(worldMapTexture, ivec2(p0.x, p1.y), 0).rgb,
        texelFetch(worldMapTexture, ivec2(p1.x, p1.y), 0).rgb, t.x);
    return mix(top, bottom, t.y);
}

void main()
{
    ivec2 screenPixel = ivec2(floor(params.drawRect.xy + inUV * params.drawRect.zw));
    ivec2 center = ivec2(params.centerRadiusStep.xy);
    ivec2 localPixel = screenPixel - center;
    int radius = int(params.centerRadiusStep.z);
    int stepSize = max(1, int(params.centerRadiusStep.w));

    int baseX = ((localPixel.x + radius) / stepSize) * stepSize - radius;
    int baseY = ((localPixel.y + radius) / stepSize) * stepSize - radius;
    int sampleWidth = min(stepSize, radius - baseX + 1);
    int sampleHeight = min(stepSize, radius - baseY + 1);
    int sampleX = baseX + sampleWidth / 2;
    int sampleY = baseY + sampleHeight / 2;
    int distanceSquared = sampleX * sampleX + sampleY * sampleY;

    bool square = params.style.y > 0.5;
    if (!square && distanceSquared > radius * radius)
    {
        outColor = vec4(0.0);
        return;
    }

    float cosine = cos(params.worldHeading.w);
    float sine = sin(params.worldHeading.w);
    float northUpX = cosine * float(sampleX) - sine * float(sampleY);
    float northUpY = sine * float(sampleX) + cosine * float(sampleY);
    vec2 worldPosition = vec2(params.worldHeading.x + northUpX * params.worldHeading.z,
        params.worldHeading.y - northUpY * params.worldHeading.z);

    vec3 color = sampleWorldMap(worldPosition);
    color.r = clamp((color.r - 0.42) * 1.20 + 0.42, 0.0, 1.0);
    color.g = clamp((color.g - 0.42) * 1.22 + 0.42, 0.0, 1.0);
    color.b = clamp((color.b - 0.42) * 1.16 + 0.42, 0.0, 1.0);

    float light = clamp(params.style.x, 0.0, 100.0) / 100.0;
    float lift = light * 0.62;
    float style = min(1.0, light / 0.55);
    color.r += (1.0 - color.r) * lift;
    color.g = (color.g + (1.0 - color.g) * lift) * (1.0 - 0.035 * style);
    color.b = (color.b + (1.0 - color.b) * lift) * (1.0 - 0.115 * style);
    float distance = sqrt(float(distanceSquared)) / float(max(radius, 1));
    float vignette = (1.02 - 0.01 * style) - (0.34 - 0.24 * style) * distance * distance;
    color = clamp(color * vignette + vec3(0.004), vec3(0.0), vec3(1.0));

    if (params.style.z > 0.5 && params.fogWorldGrid.z > 0.0 && params.fogWorldGrid.w > 0.0)
    {
        float reveal = bilinearFog(worldPosition, int(params.fogWorldGrid.z),
            int(params.fogWorldGrid.w));
        color = mix(vec3(0.30, 0.31, 0.28), color, reveal);
    }

    float quantizationSteps = params.style.x < 0.5 ? 34.0 : 48.0;
    color = floor(clamp(color, vec3(0.0), vec3(1.0)) * quantizationSteps + 0.5) /
        quantizationSteps;
    outColor = vec4(encodeTarget(color), 1.0);
}
