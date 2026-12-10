/**
 * asrAtmosphereExposureC.glsl
 * The frame's exposure, from its sky, as an incident light meter reads it: the light falling
 * on a horizontal surface at the camera, from the sky over the whole upper hemisphere and
 * from the sun after the air, as a dome meter takes it. A white surface lit by all of it
 * comes out at 1 before tone mapping. A guard then measures the sky itself, its mean luminance over the upper
 * hemisphere, and lowers the exposure so that mean stays at SKY_KEY or below: at sunset the
 * card gets little light while the sky stays bright, and the sky keeps its colour where an
 * incident meter alone blows it out. No history and nothing measured on screen, so every view
 * and every snapshot tile of the frame gets the same value. One group of 64 threads.
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#include "asrSceneCommon.glsl"

layout(local_size_x = 64) in;

layout(set = 0, binding = 1) uniform sampler samplers[4];
#include "asrAtmosphere.glsl"

const uint SAMPLES_PER_THREAD = 16u; // 1024 directions in all, on a 32 by 32 grid
// The most the sky's mean luminance may be after exposure, before tone mapping.
const float SKY_KEY = 0.5;

const vec3 LUMINANCE = vec3(0.2126, 0.7152, 0.0722); // Rec. 709
// What the ground below reflects into surfaces' ambient light, as a typical mix of grass, soil
// and paving. The atmosphere's own ground albedo is 0 (EEP skies are fitted without it), so it
// cannot serve here; without any, a face turned down gets no ambient at all.
const float BOUNCE_ALBEDO = 0.2;
shared vec4 sharedSums[64]; // rgb: cosine-weighted, a: uniform over the hemisphere's luminance
shared vec3 sharedHarmonics[64][9]; // the sky's radiance projected on the harmonics, uniform samples

void main()
{
    const uint thread = gl_LocalInvocationID.x;
    ViewRef view = ViewRef(push.view);
    const Atmosphere a = loadAtmosphere(view.atmosphere);
    // The twilight arch's source, the same in every thread (see twilightBand()).
    const vec3 band = twilightBand(a);

    // Per cell of the grid, a cosine-weighted direction over the upper hemisphere (the
    // irradiance is then pi times the mean radiance) and a uniform one (the sky's mean).
    vec3 cosineSum = vec3(0.0);
    vec3 uniformSum = vec3(0.0);
    vec3 harmonics[9];
    for (int k = 0; k < 9; ++k)
    {
        harmonics[k] = vec3(0.0);
    }
    for (uint i = 0u; i < SAMPLES_PER_THREAD; ++i)
    {
        const uint cell = thread * SAMPLES_PER_THREAD + i;
        const vec2 u = (vec2(cell % 32u, cell / 32u) + 0.5) / 32.0;
        const float phi = 2.0 * ATMOSPHERE_PI * u.y;
        const float r = sqrt(u.x);
        const vec3 cosine = vec3(r * cos(phi), r * sin(phi), sqrt(max(1.0 - u.x, 0.0)));
        cosineSum += twilightSky(a, band, cosine);
        const float z = u.x;
        const float side = sqrt(max(1.0 - z * z, 0.0));
        const vec3 uniform_ = vec3(side * cos(phi), side * sin(phi), z);
        const vec3 radiance = twilightSky(a, band, uniform_);
        uniformSum += radiance;
        float y[9];
        shBasis(uniform_, y);
        for (int k = 0; k < 9; ++k)
        {
            harmonics[k] += radiance * y[k];
        }
    }
    sharedSums[thread] = vec4(cosineSum, dot(uniformSum, LUMINANCE));
    for (int k = 0; k < 9; ++k)
    {
        sharedHarmonics[thread][k] = harmonics[k];
    }
    barrier();
    for (uint half_ = 32u; half_ > 0u; half_ >>= 1u)
    {
        if (thread < half_)
        {
            sharedSums[thread] += sharedSums[thread + half_];
            for (int k = 0; k < 9; ++k)
            {
                sharedHarmonics[thread][k] += sharedHarmonics[thread + half_][k];
            }
        }
        barrier();
    }
    if (thread != 0u)
    {
        return;
    }

    const vec3 skyIrradiance = ATMOSPHERE_PI * sharedSums[0].rgb / float(64u * SAMPLES_PER_THREAD);
    const float skyIlluminance = dot(skyIrradiance, LUMINANCE);
    const float skyMean = sharedSums[0].a / float(64u * SAMPLES_PER_THREAD);
    const vec3 position = atmosphereCamera(a);
    // The sun sets over its disc's width (the EEP sun scale: about 3 degrees either side of
    // the horizon at scale 1), not at its centre, which switched the light off between
    // elevation 0 and -0.01.
    const vec3 transmittance = lightThroughAir(a, position, a.sunDirection, acos(a.sunCosRadius));
    // A dome meter's response, as photographers meter 3D subjects: (1 + sin elevation) / 2,
    // the dome's projected area towards the sun. A flat card's sin(elevation) raised the
    // exposure so much at low sun that the sun, its bloom and whatever faces it peaked
    // near 9 degrees; at noon the two read alike. The sky stays read by the card.
    const float sunIlluminance = dot(a.sunIlluminance * transmittance, LUMINANCE) * max(0.5 + 0.5 * a.sunDirection.z, 0.0);
    // The moon's direct light, through the air and setting over its disc, metered as the sun's.
    const vec3 moonThroughAir = lightThroughAir(a, position, a.moonDirection, a.moonAngularRadius);
    const float moonIlluminance = dot(a.moonSkyLight * moonThroughAir, LUMINANCE) * max(0.5 + 0.5 * a.moonDirection.z, 0.0);
    // All the light there is, down to the airglow the sky always holds: no floor, so the eye
    // keeps adapting as twilight fades (user, 26 November 2026: from sun -18 degrees the horizon
    // slowly lifts out of the dark, blue, then warmer from -9). A fixed floor here stopped the
    // adaptation near -6 degrees while twilight dimmed about 30 times per 3 degrees, so the
    // twilight's blue never showed and the sky lit up in one step near -3.
    const float illuminance = max(skyIlluminance + sunIlluminance + moonIlluminance, 1e-9);
    ExposureRef result = ExposureRef(view.exposure);
    // Partial adaptation, as the eye's: against the sun's own illuminance above the air (a
    // noon of this EEP), the exposure follows the light by exposureAdaptation only, so the
    // scene grows lighter with the sun from night through sunset to noon. Full adaptation
    // brought every hour to noon's brightness, and the guard below then dipped the scene
    // where the haze glows around a sun on the horizon (measured in asrenderer_test --sky
    // haze --sun-elevation: 83 at -3 degrees, 54 at +1.5, 83 at +6; now 35, 41, 59).
    const float noon = max(dot(a.sunIlluminance, LUMINANCE), 1e-9);
    const float adaptation = clamp(view.exposureAdaptation, 0.0, 1.0);
    const float adapted = ATMOSPHERE_PI / illuminance * pow(min(illuminance / noon, 1.0), 1.0 - adaptation);

    // The guard only lowers.
    result.exposure = min(adapted, SKY_KEY / max(skyMean, 1e-9));
    result.illuminance = illuminance;
    result.twilightBand = band;
    result.skyIrradiance = skyIrradiance;

    // Surface lighting. Sun and moon: their illuminance on a face turned to them, through the
    // air at the camera, setting over their discs as the meter has them.
    const vec3 sunLight = a.sunIlluminance * transmittance;
    const vec3 moonLight = a.moonSkyLight * moonThroughAir;
    result.sunLight = sunLight;
    result.sunDirection = a.sunDirection;
    result.moonLight = moonLight;
    result.moonDirection = a.moonDirection;
    // Ambient: the upper hemisphere's uniform samples (pdf 1 / 2 pi) give the sky's harmonics.
    // The ground below is a uniform radiance, BOUNCE_ALBEDO of all the light falling on it;
    // over the lower hemisphere it only reaches the constant and z terms (the rest integrate
    // to 0). Then the cosine convolution turns radiance into irradiance.
    vec3 coefficients[9];
    for (int k = 0; k < 9; ++k)
    {
        coefficients[k] = sharedHarmonics[0][k] * (2.0 * ATMOSPHERE_PI / float(64u * SAMPLES_PER_THREAD));
    }
    const vec3 groundIrradiance = skyIrradiance + sunLight * max(a.sunDirection.z, 0.0) + moonLight * max(a.moonDirection.z, 0.0);
    const vec3 ground = groundIrradiance * (BOUNCE_ALBEDO / ATMOSPHERE_PI);
    coefficients[0] += ground * (0.282095 * 2.0 * ATMOSPHERE_PI);
    coefficients[2] -= ground * (0.488603 * ATMOSPHERE_PI);
    const float bands[9] = float[9](ATMOSPHERE_PI, 2.0 * ATMOSPHERE_PI / 3.0, 2.0 * ATMOSPHERE_PI / 3.0, 2.0 * ATMOSPHERE_PI / 3.0,
                                    ATMOSPHERE_PI / 4.0, ATMOSPHERE_PI / 4.0, ATMOSPHERE_PI / 4.0, ATMOSPHERE_PI / 4.0, ATMOSPHERE_PI / 4.0);
    for (int k = 0; k < 9; ++k)
    {
        result.ambient[k] = vec4(coefficients[k] * bands[k], 0.0);
    }
    // ambient[0].w: what surfaces' ambient is multiplied by, so its mean over every facing is
    // at least the EEP sky's share of the sunlight (SkyInput::ambientShare). It only raises,
    // and goes as the sunlight goes, so a moonless night keeps its own ambient.
    const float mean = dot(coefficients[0], LUMINANCE) * ATMOSPHERE_PI * 0.282095;
    const float share = AtmosphereRef(view.atmosphere).moonTint.w;
    result.ambient[0].w = max(share * dot(sunLight, LUMINANCE) / max(mean, 1e-12), 1.0);
}
