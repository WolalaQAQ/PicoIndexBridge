#version 310 es
precision highp float;

in vec2 Texcoord;
in vec4 vColor;
in float texcoordUOffset;
in vec3 vWorldNormal;
in vec3 vViewDir;

layout(location = 0) out vec4 Out_FragColor;

uniform sampler2D baseColorMap;
uniform vec4 fvMatDiffuse;

void main()
{
    if (Texcoord.y < 0.0703125)
    {
        vec2 batUV = vec2(Texcoord.x + texcoordUOffset, Texcoord.y);
        vec4 batColor = texture(baseColorMap, batUV) * fvMatDiffuse;
        if (batColor.a < 0.05)
        {
            discard;
        }
        Out_FragColor = batColor;
        return;
    }

    vec4 baseColor = texture(baseColorMap, Texcoord) * fvMatDiffuse;
    if (baseColor.a < 0.01)
    {
        discard;
    }

    vec3 N = normalize(vWorldNormal);
    vec3 V = normalize(vViewDir);
    // Crisp studio 3-point + hemisphere shading so Valve Index Knuckles contours pop in passthrough
    vec3 Lkey  = normalize(vec3(0.35, 0.85, 0.40));
    vec3 Lfill = normalize(vec3(-0.65, 0.25, -0.55));
    float ndlKey  = max(dot(N, Lkey), 0.0);
    float ndlFill = max(dot(N, Lfill), 0.0);
    float hemi    = 0.5 + 0.5 * N.y;

    vec3 Hkey = normalize(Lkey + V);
    float spec = pow(max(dot(N, Hkey), 0.0), 28.0) * 0.28;
    float fresnel = pow(1.0 - max(dot(N, V), 0.0), 3.0) * 0.14;

    float diffuseTerm = 0.34 + 0.20 * hemi + 0.62 * ndlKey + 0.22 * ndlFill;
    vec3 lit = baseColor.rgb * diffuseTerm + vec3(spec + fresnel);
    Out_FragColor = vec4(clamp(lit, 0.0, 1.0), baseColor.a) * vColor;
}
