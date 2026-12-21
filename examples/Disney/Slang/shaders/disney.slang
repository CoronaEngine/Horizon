// Direct lighting for the Disney material grid. Ocarina provides the surface
// values and handles environment sampling and tone mapping in the same pass.
static const float PI = 3.14159265358979323846;

float sqr(float x) { return x * x; }

float SchlickFresnel(float u)
{
    float m = clamp(1.0 - u, 0.0, 1.0);
    return m * m * m * m * m;
}

float GTR1(float NdotH, float a)
{
    float a2 = a * a;
    float t = 1.0 + (a2 - 1.0) * NdotH * NdotH;
    return (a2 - 1.0) / (PI * log(a2) * t);
}

float GTR2_aniso(float NdotH, float HdotX, float HdotY, float ax, float ay)
{
    float d = sqr(HdotX / ax) + sqr(HdotY / ay) + NdotH * NdotH;
    return 1.0 / (PI * ax * ay * d * d);
}

float smithG_GGX(float NdotV, float alphaG)
{
    float a = alphaG * alphaG;
    float b = NdotV * NdotV;
    return 1.0 / (NdotV + sqrt(a + b - a * b));
}

float smithG_GGX_aniso(float NdotV, float VdotX, float VdotY, float ax, float ay)
{
    return 1.0 / (NdotV + sqrt(sqr(VdotX * ax) + sqr(VdotY * ay) + sqr(NdotV)));
}

float3 disneyDirect(float3 N, float3 V, float3 L, float3 Cdlin, float3 Ctint,
                    float3 Cspec0, float metallic, float4 mat1, float4 mat2, float clearcoatGloss)
{
    float NdotL = dot(N, L);
    float NdotV = dot(N, V);
    if (NdotL <= 0.0 || NdotV <= 0.0) return float3(0.0);

    float roughness = clamp(mat1.x, 0.001, 1.0);
    float subsurface = mat1.w;
    float anisotropic = mat2.x;
    float sheen = mat2.y;
    float sheenTint = mat2.z;
    float clearcoat = mat2.w;

    float3 X = cross(N, float3(0.0, 1.0, 0.0));
    if (dot(X, X) < 1e-4) X = cross(N, float3(1.0, 0.0, 0.0));
    X = normalize(X);
    float3 Y = normalize(cross(N, X));
    float3 H = normalize(L + V);
    float NdotH = dot(N, H);
    float LdotH = dot(L, H);

    float FL = SchlickFresnel(NdotL);
    float FV = SchlickFresnel(NdotV);
    float Fd90 = 0.5 + 2.0 * LdotH * LdotH * roughness;
    float Fd = lerp(1.0, Fd90, FL) * lerp(1.0, Fd90, FV);
    float Fss90 = LdotH * LdotH * roughness;
    float Fss = lerp(1.0, Fss90, FL) * lerp(1.0, Fss90, FV);
    float ss = 1.25 * (Fss * (1.0 / (NdotL + NdotV) - 0.5) + 0.5);
    float FH = SchlickFresnel(LdotH);
    float3 Fsheen = FH * sheen * lerp(float3(1.0), Ctint, sheenTint);
    float3 diffuse = ((1.0 / PI) * lerp(Fd, ss, subsurface) * Cdlin + Fsheen) * (1.0 - metallic);

    float aspect = sqrt(1.0 - anisotropic * 0.9);
    float ax = max(0.001, sqr(roughness) / aspect);
    float ay = max(0.001, sqr(roughness) * aspect);
    float Ds = GTR2_aniso(NdotH, dot(H, X), dot(H, Y), ax, ay);
    float3 Fs = lerp(Cspec0, float3(1.0), FH);
    float Gs = smithG_GGX_aniso(NdotL, dot(L, X), dot(L, Y), ax, ay);
    Gs *= smithG_GGX_aniso(NdotV, dot(V, X), dot(V, Y), ax, ay);
    float3 specular = Gs * Fs * Ds;
    if (clearcoat > 0.0) {
        float Dr = GTR1(NdotH, lerp(0.1, 0.001, clearcoatGloss));
        float Fr = lerp(0.04, 1.0, FH);
        float Gr = smithG_GGX(NdotL, 0.25) * smithG_GGX(NdotV, 0.25);
        specular += 0.25 * clearcoat * Gr * Fr * Dr;
    }
    return (diffuse + specular) * clamp(NdotL, 0.0, 1.0) * 2.0;
}
