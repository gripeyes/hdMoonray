// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <pxr/base/gf/vec3f.h>
#include <algorithm>
#include <cmath>

namespace hdMoonray {
// Integrate relative Planck radiance at 5 nm spacing, normalized to Y=1
// so intensity remains the artist's luminance control. Keep the signed
// Rec.709 basis until OCIO has transformed it into the working gamut.
inline pxr::GfVec3f physicalTemperatureRGB(float kelvin)
{
    static constexpr double observer[][3] = {
#include "TemperatureObserver.inc"
    };
    const double t = std::isfinite(kelvin) ? std::clamp(kelvin,1000.f,40000.f) : 6500.f;
    double x=0, y=0, z=0, nm=360;
    for (const auto& cmf : observer) {
        const double w = 560./nm;
        const double radiance = (w*w)*(w*w)*w/std::expm1(14387768.77/(nm*t));
        x += cmf[0]*radiance;
        y += cmf[1]*radiance;
        z += cmf[2]*radiance;
        nm += 5.;
    }
    x /= y;
    z /= y;
    return pxr::GfVec3f(3.2404542*x - 1.5371385 - .4985314*z,
                        -.969266*x + 1.8760108 + .041556*z,
                        .0556434*x - .2040259 + 1.0572252*z);
}
}
