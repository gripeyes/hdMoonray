// SPDX-License-Identifier: Apache-2.0

#include <hydramoonray/NullRenderer.h>
#include <hydramoonray/PhysicalTemperature.h>
#include <hydramoonray/light.h>
#include <hydramoonray/renderDelegate.h>
#include <hydramoonray/tokens.h>

#include <pxr/base/gf/matrix4d.h>
#include <pxr/imaging/hd/renderIndex.h>
#include <pxr/imaging/hd/sceneDelegate.h>
#include <pxr/usd/sdf/assetPath.h>

#include <algorithm>
#include <cmath>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>

using namespace pxr;
using namespace hdMoonray;

namespace {

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

class LightParams final : public HdSceneDelegate
{
public:
    explicit LightParams(HdRenderIndex* index) : HdSceneDelegate(index, SdfPath("/fixtures")) {}

    VtValue GetLightParamValue(const SdfPath&, const TfToken& name) override
    {
        const auto it = values.find(name);
        return it == values.end() ? VtValue() : it->second;
    }

    bool GetVisible(const SdfPath&) override { return true; }
    GfMatrix4d GetTransform(const SdfPath&) override { return GfMatrix4d(1.0); }

    SdfPath GetInstancerId(const SdfPath& primId) override
    {
        return primId == instancedLight ? instancer : SdfPath();
    }

    SdfPathVector GetInstancerPrototypes(const SdfPath&) override { return {instancedLight}; }
    VtIntArray GetInstanceIndices(const SdfPath&, const SdfPath&) override { return indices; }
    GfMatrix4d GetInstancerTransform(const SdfPath&) override { return GfMatrix4d(1.0); }

    std::map<TfToken, VtValue> values;
    SdfPath instancedLight;
    SdfPath instancer;
    VtIntArray indices;
};

void sync(HdMoonray_RenderDelegate& renderer, LightParams& params, HdMoonray_Light& light,
          HdDirtyBits bits = HdLight::DirtyParams)
{
    light.Sync(&params, renderer.GetRenderParam(), &bits);
    require(!bits, "light left dirty bits behind");
}

rdl2::SceneObject& getLight(HdMoonray_RenderDelegate& renderer, const SdfPath& id,
                            const std::string& className, const std::string& suffix = {})
{
    auto* object = renderer.scene().get(id, suffix);
    require(object && object->getSceneClass().getName() == className, "unexpected light class");
    require(object->get<rdl2::Bool>("on"), "light is off");
    return *object;
}

void checkColor(const rdl2::Rgb& actual, const GfVec3f& expected, const char* message)
{
    require(std::abs(actual.r - expected[0]) < 1e-5f &&
            std::abs(actual.g - expected[1]) < 1e-5f &&
            std::abs(actual.b - expected[2]) < 1e-5f, message);
}

void testInstancedDefaultLight()
{
    HdMoonray_RenderDelegate renderer(new NullRenderer);
    std::unique_ptr<HdRenderIndex> index(HdRenderIndex::New(&renderer, {}));
    LightParams params(index.get());
    params.instancedLight = SdfPath("/fixtures/instanced");
    params.instancer = SdfPath("/fixtures/instancer");
    params.indices = VtIntArray{0};
    index->InsertInstancer(&params, params.instancer);

    MoonrayAssignment assignment;
    renderer.scene().updateAssignmentFromCategories(assignment, {});
    const auto* fallback = renderer.sceneContext().getSceneObject("/DEFAULT/defaultLight");
    require(fallback && fallback->get<rdl2::Bool>("on"), "fallback did not start active");

    HdMoonray_Light light(HdPrimTypeTokens->sphereLight, params.instancedLight);
    sync(renderer, params, light, HdLight::AllDirty);
    const auto& copy = getLight(renderer, params.instancedLight, "SphereLight", "_i0");
    require(!fallback->get<rdl2::Bool>("on"), "fallback stayed on alongside a copy");

    params.indices.clear();
    sync(renderer, params, light);
    require(!copy.get<rdl2::Bool>("on") && fallback->get<rdl2::Bool>("on"),
            "zero copies suppressed fallback lighting");

    params.indices = VtIntArray{0};
    sync(renderer, params, light);
    require(copy.get<rdl2::Bool>("on") && !fallback->get<rdl2::Bool>("on"),
            "restored copy did not suppress the fallback");

    params.instancer = SdfPath();
    sync(renderer, params, light, HdLight::AllDirty);
    getLight(renderer, params.instancedLight, "SphereLight");
    require(!copy.get<rdl2::Bool>("on") && !fallback->get<rdl2::Bool>("on"),
            "detaching did not transfer illumination to the prototype");
    light.Finalize(renderer.GetRenderParam());
    require(fallback->get<rdl2::Bool>("on"), "deleting the last fixture did not restore the fallback");
}

void testSphereShaping(HdMoonray_RenderDelegate& renderer, LightParams& params)
{
    const SdfPath id("/fixtures/shapedSphere");
    HdMoonray_Light light(HdPrimTypeTokens->sphereLight, id);
    const TfToken useShaping("inputs:moonray:use_shaping");
    const auto angle = HdLightTokens->shapingConeAngle;
    const auto focus = HdLightTokens->shapingFocus;
    const auto softness = HdLightTokens->shapingConeSoftness;
    const auto tint = HdLightTokens->shapingFocusTint;
    const GfVec3f focusColor(0.9f, 0.6f, 0.4f);
    params.values = {{angle, VtValue(45.0f)}, {focus, VtValue(2.0f)},
                     {softness, VtValue(0.25f)}, {tint, VtValue(focusColor)},
                     {HdLightTokens->radius, VtValue(0.75f)}};

    sync(renderer, params, light, light.GetInitialDirtyBitsMask());
    auto& spot = getLight(renderer, id, "SpotLight");
    require(spot.get<rdl2::Float>("outer_cone_angle") == 90.0f, "legacy spotlight apex changed");

    params.values[useShaping] = VtValue(true);
    sync(renderer, params, light);
    auto& sphere = getLight(renderer, id, "SphereLight", "_SphereLight");
    require(!spot.get<rdl2::Bool>("on"), "old spotlight stayed on");
    require(sphere.get<rdl2::Bool>("use_shaping"), "sphere shaping was not enabled");
    require(sphere.get<rdl2::Float>("radius") == 0.75f, "emitter radius changed");
    require(sphere.get<rdl2::Float>("cone_angle") == 45.0f, "sphere cone half angle changed");
    require(sphere.get<rdl2::Float>("emission_focus") == 2.0f, "sphere focus missing");
    require(sphere.get<rdl2::Float>("cone_softness") == 0.25f, "sphere softness missing");
    checkColor(sphere.get<rdl2::Rgb>("focus_tint"),
               renderer.colorManagement().toWorkingSpace(focusColor), "sphere focus tint missing");

    params.values[angle] = VtValue(220.0f);
    params.values.erase(focus);
    params.values.erase(softness);
    params.values.erase(tint);
    sync(renderer, params, light);
    require(sphere.get<rdl2::Float>("cone_angle") == 180.0f, "sphere cone was not clamped");
    require(sphere.get<rdl2::Float>("emission_focus") == 0.0f, "sphere focus was not reset");
    require(sphere.get<rdl2::Float>("cone_softness") == 0.0f, "sphere softness was not reset");
    checkColor(sphere.get<rdl2::Rgb>("focus_tint"), GfVec3f(0.0f), "sphere tint was not reset");

    params.values.erase(angle);
    sync(renderer, params, light);
    const auto* cone = sphere.getSceneClass().getAttribute("cone_angle");
    require(sphere.get<rdl2::Float>("cone_angle") == cone->getDefaultValue<rdl2::Float>(),
            "blocked sphere cone did not reset");

    params.values[angle] = VtValue(30.0f);
    params.values.erase(useShaping);
    sync(renderer, params, light);
    require(getLight(renderer, id, "SpotLight").get<rdl2::Float>("outer_cone_angle") == 60.0f,
            "legacy spot cone was not restored");
    require(!sphere.get<rdl2::Bool>("on"), "old sphere stayed on");

    light.Finalize(renderer.GetRenderParam());
    require(!spot.get<rdl2::Bool>("on"), "deleted fixture stayed on");
}

void testIes(HdMoonray_RenderDelegate& renderer, LightParams& params,
             const TfToken& type, const std::string& className, bool explicitSpot = false)
{
    const SdfPath id = SdfPath("/fixtures").AppendChild(TfToken(className));
    HdMoonray_Light light(type, id);
    const TfToken useIes("moonray:use_ies");
    const auto file = HdLightTokens->shapingIesFile;
    const auto scale = HdLightTokens->shapingIesAngleScale;
    const auto normalize = HdLightTokens->shapingIesNormalize;
    params.values = {{useIes, VtValue(true)},
                     {HdLightTokens->shapingConeAngle, VtValue(45.0f)},
                     {file, VtValue(SdfAssetPath("fixture.ies", "/resolved/fixture.ies"))},
                     {scale, VtValue(-0.75f)}, {normalize, VtValue(true)}};
    if (explicitSpot) params.values[HdMoonrayTokens->moonray_class] = VtValue(TfToken("SpotLight"));

    sync(renderer, params, light, light.GetInitialDirtyBitsMask());
    auto& object = getLight(renderer, id, className);
    require(object.get<rdl2::Bool>("use_ies"), "IES was not enabled");
    require(object.get<rdl2::String>("ies_file") == "/resolved/fixture.ies", "resolved IES asset missing");
    require(object.get<rdl2::Float>("ies_angle_scale") == -0.75f, "IES angle scale missing");
    require(object.get<rdl2::Bool>("ies_normalize"), "IES normalization missing");

    params.values[file] = VtValue(SdfAssetPath("profiles/edited.ies"));
    sync(renderer, params, light);
    require(object.get<rdl2::String>("ies_file") == "profiles/edited.ies", "IES edit did not arrive");

    params.values.erase(file);
    params.values.erase(scale);
    params.values.erase(normalize);
    sync(renderer, params, light);
    require(object.get<rdl2::String>("ies_file").empty(), "IES asset was not reset");
    require(object.get<rdl2::Float>("ies_angle_scale") == 0.0f, "IES scale was not reset");
    require(!object.get<rdl2::Bool>("ies_normalize"), "IES normalization was not reset");

    params.values.erase(useIes);
    params.values[file] = VtValue(SdfAssetPath("ignored.ies"));
    sync(renderer, params, light);
    const bool implicitSpot = !explicitSpot && type != HdPrimTypeTokens->rectLight;
    const auto& active = implicitSpot ? getLight(renderer, id, "SpotLight", "_SpotLight") : object;
    require(!active.get<rdl2::Bool>("use_ies"), "IES option was not reset");
    require(active.get<rdl2::String>("ies_file").empty(), "disabled IES mapped the USD asset");
    if (implicitSpot) require(!object.get<rdl2::Bool>("on"), "old IES emitter stayed on");

    light.Finalize(renderer.GetRenderParam());
    require(!active.get<rdl2::Bool>("on"), "deleted IES light stayed on");
}

void testTemperature(HdMoonray_RenderDelegate& renderer, LightParams& params)
{
    const SdfPath id("/fixtures/temperature");
    HdMoonray_Light light(HdPrimTypeTokens->rectLight, id);
    const TfToken physical("inputs:moonray:physical_temperature");
    const GfVec3f authoredColor(0.7f, 0.8f, 0.9f);
    constexpr float kelvin = 3200.0f;
    const auto temperature = HdLightTokens->colorTemperature;
    params.values = {{HdLightTokens->color, VtValue(authoredColor)},
                     {HdLightTokens->enableColorTemperature, VtValue(true)},
                     {temperature, VtValue(kelvin)},
                     {physical, VtValue(false)}};

    sync(renderer, params, light, light.GetInitialDirtyBitsMask());
    const auto& object = getLight(renderer, id, "RectLight");
    const auto legacy = object.get<rdl2::Rgb>("color");
    const GfVec3f workingColor = renderer.colorManagement().toWorkingSpace(authoredColor);
    // The blackbody tint is the default
    params.values.erase(physical);
    for (const float physicalKelvin : {kelvin, 1000.0f}) {
        params.values[temperature] = VtValue(physicalKelvin);
        sync(renderer, params, light);
        GfVec3f tint = renderer.colorManagement().toWorkingSpace(
            physicalTemperatureRGB(physicalKelvin), TfToken("lin_rec709"));
        for (int channel = 0; channel < 3; ++channel) {
            tint[channel] = std::max(0.0f, tint[channel]);
        }
        checkColor(object.get<rdl2::Rgb>("color"), GfCompMult(workingColor, tint), "physical tint missing");
    }

    params.values[physical] = VtValue(false);
    params.values[temperature] = VtValue(kelvin);
    sync(renderer, params, light);
    checkColor(object.get<rdl2::Rgb>("color"), GfVec3f(legacy.r, legacy.g, legacy.b),
               "legacy temperature was not restored");

    params.values[physical] = VtValue(true);
    params.values.erase(HdLightTokens->enableColorTemperature);
    sync(renderer, params, light);
    checkColor(object.get<rdl2::Rgb>("color"), workingColor, "disabled temperature tinted the light");
    light.Finalize(renderer.GetRenderParam());
}

void testShadow(HdMoonray_RenderDelegate& renderer, LightParams& params)
{
    const SdfPath id("/fixtures/shadow");
    HdMoonray_Light light(HdPrimTypeTokens->rectLight, id);
    const TfToken native("moonray:max_shadow_distance");
    params.values = {{HdLightTokens->shadowEnable, VtValue(true)},
                     {HdLightTokens->shadowDistance, VtValue(-1.0f)}};
    sync(renderer, params, light, light.GetInitialDirtyBitsMask());
    const auto& object = getLight(renderer, id, "RectLight");
    const auto distance = [&]() { return object.get<rdl2::Float>("max_shadow_distance"); };
    require(distance() == 0.0f, "default shadow is not unlimited");

    params.values[HdLightTokens->shadowDistance] = VtValue(3.0f);
    sync(renderer, params, light);
    require(distance() == 3.0f, "shadow distance missing");

    params.values[HdLightTokens->shadowEnable] = VtValue(false);
    sync(renderer, params, light);
    require(distance() > 0.0f && distance() < 1e-4f, "shadow was not disabled");

    params.values[native] = VtValue(5.0f);
    sync(renderer, params, light);
    require(distance() == 5.0f, "native shadow distance did not take precedence");

    params.values.clear();
    sync(renderer, params, light);
    require(distance() == 0.0f, "shadow distance was not reset");
    light.Finalize(renderer.GetRenderParam());
}

void testLobeMultipliers(HdMoonray_RenderDelegate& renderer, LightParams& params)
{
    const SdfPath id("/fixtures/lobeMultipliers");
    HdMoonray_Light light(HdPrimTypeTokens->rectLight, id);
    params.values.clear();
    sync(renderer, params, light, light.GetInitialDirtyBitsMask());
    const auto& object = getLight(renderer, id, "RectLight");
    const auto matches = [&](float diffuse, float specular) {
        return object.get<rdl2::Float>("diffuse_multiplier") == diffuse &&
               object.get<rdl2::Float>("specular_multiplier") == specular;
    };
    require(matches(1.0f, 1.0f), "lobe multipliers are not neutral");

    params.values = {{HdLightTokens->diffuse, VtValue(0.25f)}, {HdLightTokens->specular, VtValue(2.0f)}};
    sync(renderer, params, light);
    require(matches(0.25f, 2.0f), "lobe multipliers missing");

    params.values = {{HdLightTokens->shadowColor, VtValue(GfVec3f(0.5f, 0.25f, 0.0f))}};
    sync(renderer, params, light);
    require(object.get<rdl2::Rgb>("shadow_color") != rdl2::Rgb(0.0f), "shadow color missing");

    params.values.clear();
    sync(renderer, params, light);
    require(matches(1.0f, 1.0f), "lobe multipliers were not reset");
    require(object.get<rdl2::Rgb>("shadow_color") == rdl2::Rgb(0.0f), "shadow color was not reset");
    light.Finalize(renderer.GetRenderParam());
}

void testNearDistance(HdMoonray_RenderDelegate& renderer, LightParams& params)
{
    const SdfPath id("/fixtures/nearDistance");
    HdMoonray_Light light(HdPrimTypeTokens->rectLight, id);
    const TfToken nearDistance("inputs:moonray:intensity_near_distance");
    params.values.clear();
    sync(renderer, params, light, light.GetInitialDirtyBitsMask());
    auto& object = getLight(renderer, id, "RectLight");
    const auto filters = [&]() -> const rdl2::SceneObjectVector& {
        return object.get<rdl2::SceneObjectVector>("light_filters");
    };
    require(filters().empty() && !renderer.scene().get(id, "_nearDistance"),
            "unused near distance created a filter");

    params.values[nearDistance] = VtValue(0.5f);
    sync(renderer, params, light);
    require(filters().size() == 1, "near distance filter missing");
    const rdl2::SceneObject* filter = filters()[0];
    require(filter->getSceneClass().getName() == "DecayLightFilter" &&
            filter->get<rdl2::Bool>("on") &&
            filter->get<rdl2::Float>("intensity_near_distance") == 0.5f &&
            !filter->get<rdl2::Bool>("falloff_near") && !filter->get<rdl2::Bool>("falloff_far"),
            "near distance filter has wrong settings");

    params.values[nearDistance] = VtValue(2.0);
    sync(renderer, params, light);
    require(filters().size() == 1 && filters()[0] == filter &&
            filter->get<rdl2::Float>("intensity_near_distance") == 2.0f, "near distance edit did not arrive");

    params.values[nearDistance] = VtValue(0.0f);
    sync(renderer, params, light);
    require(filters().empty(), "zero near distance kept the filter");

    params.values[nearDistance] = VtValue(1.0f);
    sync(renderer, params, light);
    require(filters().size() == 1, "near distance was not restored");
    params.values.erase(nearDistance);
    sync(renderer, params, light);
    require(filters().empty(), "removed near distance kept the filter");

    params.values[nearDistance] = VtValue(1.0f);
    sync(renderer, params, light);
    light.Finalize(renderer.GetRenderParam());
    require(!filter->get<rdl2::Bool>("on"), "deleted light left its filter on");

    const SdfPath distantId("/fixtures/nearDistanceDistant");
    HdMoonray_Light distant(HdPrimTypeTokens->distantLight, distantId);
    sync(renderer, params, distant, distant.GetInitialDirtyBitsMask());
    require(getLight(renderer, distantId, "DistantLight")
                .get<rdl2::SceneObjectVector>("light_filters").empty(),
            "distant light got a near distance");
    distant.Finalize(renderer.GetRenderParam());
}

} // namespace

int main()
{
    try {
        testInstancedDefaultLight();
        HdMoonray_RenderDelegate renderer(new NullRenderer);
        std::unique_ptr<HdRenderIndex> index(HdRenderIndex::New(&renderer, {}));
        LightParams params(index.get());
        testSphereShaping(renderer, params);
        testIes(renderer, params, HdPrimTypeTokens->rectLight, "RectLight");
        testIes(renderer, params, HdPrimTypeTokens->diskLight, "DiskLight");
        testIes(renderer, params, HdPrimTypeTokens->sphereLight, "SphereLight");
        testIes(renderer, params, HdPrimTypeTokens->diskLight, "SpotLight", true);
        testTemperature(renderer, params);
        testShadow(renderer, params);
        testLobeMultipliers(renderer, params);
        testNearDistance(renderer, params);
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 0;
}
