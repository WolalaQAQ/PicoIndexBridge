#version 310 es

#extension GL_OVR_multiview2 : require

layout(num_views = 2) in;

#define VIEW_ID gl_ViewID_OVR
#define VIEW_COUNT 2
precision mediump float;

layout(shared, binding = 0) uniform xPerFrameTranform
{
        vec4    cameraArg;
        vec4    cameraLeft[VIEW_COUNT];
        vec4    cameraDir[VIEW_COUNT];
        vec4    cameraUp[VIEW_COUNT];
        vec4    cameraPos[VIEW_COUNT];

        mat4    matView[VIEW_COUNT];
        mat4    matProj;
        mat4    matViewProj[VIEW_COUNT];
        mat4    matViewInverse[VIEW_COUNT];
        mat4    matProjInverse;
        mat4    matViewProjInverse[VIEW_COUNT];
        vec4    timeArgs;
        vec4    randPerFrame;
};

layout(shared, binding = 1) uniform xPerMeshInfo
{
    mat4   matWorld;
    mat4   matWorldInverse;
    mat4   matWorldNormal;
    mat4   matWorldNormalTransposeInverse;

    vec4   aabb_center;
    vec4   aabb_size;
    vec4   randomOnceValues;
};

layout(shared, binding = 2) uniform xBoneMatrix
{
    mat4 boneMatrix[72];
    int  boneHeightLightIndices[72];
};

layout(location = 0) in vec3 Position;
layout(location = 1) in vec3 Normal;
layout(location = 2) in vec2 UV;
layout(location = 7) in ivec4 Indices;
layout(location = 8) in vec4 Weights;

out vec2 Texcoord;
out vec4 vColor;
out float texcoordUOffset;
out vec3 vWorldNormal;
out vec3 vViewDir;

uniform vec4 boneHighLightColor;
uniform int midBoneNumber;
uniform mat4 leftMatrix;
uniform mat4 rightMatrix;
uniform float leftTexcoordUOffset;
uniform float rightTexcoordUOffset;

void main(void)
{
    vColor = vec4(1.0, 1.0, 1.0, 1.0);
    mat4 boneTransform  = boneMatrix[int(Indices.x)] * Weights.x;
         boneTransform += boneMatrix[int(Indices.y)] * Weights.y;
         boneTransform += boneMatrix[int(Indices.z)] * Weights.z;
         boneTransform += boneMatrix[int(Indices.w)] * Weights.w;

    mat4 tempWorldMat = matWorld;
    if (int(Indices.x) >= midBoneNumber)
    {
        tempWorldMat = leftMatrix;
        texcoordUOffset = leftTexcoordUOffset;
    }
    else
    {
        tempWorldMat = rightMatrix;
        texcoordUOffset = rightTexcoordUOffset;
    }

    vec4 skinPosition = boneTransform * vec4(Position, 1.0);
    vec4 worldPos = tempWorldMat * skinPosition;
    vec3 skinNormal = mat3(boneTransform) * Normal;
    vWorldNormal = normalize(mat3(tempWorldMat) * skinNormal);
    vViewDir = normalize(cameraPos[VIEW_ID].xyz - worldPos.xyz);

    for (int i = 0; i < 4; i++)
    {
        if (Weights[i] > 0.0 && bool(boneHeightLightIndices[Indices[i]]) == true)
        {
            vColor = boneHighLightColor;
        }
    }

    gl_Position = matProj * matView[VIEW_ID] * worldPos;
    Texcoord = UV;
}
