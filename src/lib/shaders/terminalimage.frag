// SPDX-License-Identifier: GPL-2.0-or-later
#version 440
layout(location = 0) in vec2 imageCoordinate;
layout(location = 0) out vec4 color;
layout(binding = 1) uniform sampler2D imagePixels;
layout(std140, binding = 0) uniform ImageUniforms {
    mat4 matrix;
    float opacity;
    vec4 cropLimits;
} image;
void main()
{
    vec2 coordinate = clamp(imageCoordinate, image.cropLimits.xy, image.cropLimits.zw);
    color = texture(imagePixels, coordinate) * image.opacity;
}
