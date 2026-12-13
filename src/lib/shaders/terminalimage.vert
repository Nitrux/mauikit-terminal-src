// SPDX-License-Identifier: GPL-2.0-or-later
#version 440
layout(location = 0) in vec4 position;
layout(location = 1) in vec2 sourceCoordinate;
layout(location = 0) out vec2 imageCoordinate;
layout(std140, binding = 0) uniform ImageUniforms {
    mat4 matrix;
    float opacity;
    vec4 cropLimits;
} image;
void main()
{
    imageCoordinate = sourceCoordinate;
    gl_Position = image.matrix * position;
}
