// SPDX-License-Identifier: Apache-2.0

#include <hydramoonray/ColorManagement.h>
#include <hydramoonray/ValueConverter.h>
#include <hydramoonray/mesh.h>
#include <hydramoonray/renderPass.h>
#include <hydramoonray/shader_utils.h>

#include <pxr/usd/sdf/assetPath.h>
#include <scene_rdl2/scene/rdl2/SceneContext.h>

#include <cstdlib>
#include <iostream>
#include <stdexcept>

using namespace pxr;
using namespace hdMoonray;
using namespace scene_rdl2::rdl2;

namespace {

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

void testExplicitColorConfigRefresh()
{
    ColorManagement color;
    const char* env = std::getenv("OCIO");
    const bool hadEnv = env != nullptr;
    const std::string original = env ? env : "";
    const std::string changed = original + ".test-refresh";
    setenv("OCIO", changed.c_str(), 1);
    const bool reloadedBySetting = color.setRenderingColorSpace(TfToken());
    require(!color.refreshConfig(false), "native scene index adopted a partial config change");
    const bool reloadedByRefresh = color.refreshConfig();
    const bool reloadedTwice = color.refreshConfig();
    if (hadEnv) setenv("OCIO", original.c_str(), 1);
    else unsetenv("OCIO");
    color.refreshConfig();

    require(!reloadedBySetting, "setting the same target adopted a different config");
    require(reloadedByRefresh && !reloadedTwice, "config refresh did not adopt the change once");
}

void testRenderRoute()
{
    require(useRenderPassState(false, false, false),
            "missing RenderSettings did not use render-pass state");
    require(useRenderPassState(true, true, false),
            "Houdini viewport did not use render-pass state");
    require(useRenderPassState(true, false, true),
            "client-owned AOV buffers selected direct product rendering");
    require(!useRenderPassState(true, false, false),
            "unbound batch product did not select direct rendering");
}

void testMeshResolution()
{
    require(meshResolutionForDisplayStyle(true, 8) == 1.0f,
            "polygon display refinement changed displacement resolution");
    require(meshResolutionForDisplayStyle(false, 8) == 256.0f,
            "subdivision display refinement lost its existing resolution");
}

void testReservedAttributeMaps()
{
    HdMaterialNode node;
    node.identifier = TfToken("AttributeMap");
    node.parameters[TfToken("primitive_attribute_name")] = VtValue(std::string("P"));
    require(reservedAttributeMapMode(node) == 1, "P did not select position mode");
    node.parameters[TfToken("primitive_attribute_name")] = VtValue(std::string("N"));
    require(reservedAttributeMapMode(node) == 3, "N did not select normal mode");
    node.parameters[TfToken("primitive_attribute_name")] = VtValue(std::string("custom"));
    require(reservedAttributeMapMode(node) == -1, "custom attribute was rewritten");
    node.parameters[TfToken("primitive_attribute_name")] = VtValue(std::string("P"));
    node.parameters[TfToken("map_type")] = VtValue(TfToken("primitive attribute"));
    require(reservedAttributeMapMode(node) == -1, "explicit map_type was overwritten");
}

void testValueConversions()
{
    SceneContext context;
    context.setProxyModeEnabled(true);

    SceneObject* image = context.createSceneObject("UsdUVTexture", "/test/image");
    const Attribute* file = image->getSceneClass().getAttribute("file");
    require(file && file->getType() == TYPE_STRING, "UsdUVTexture.file unavailable");

    image->beginUpdate();
    ValueConverter::setAttribute(image, file,
        VtValue(SdfAssetPath("authored.tx", "/resolved/authored.tx")));
    image->endUpdate();
    require(image->get(AttributeKey<String>(*file)) == "/resolved/authored.tx",
            "resolved asset path was not used");

    image->beginUpdate();
    ValueConverter::setAttribute(image, file, VtValue(SdfAssetPath("fallback.tx")));
    image->endUpdate();
    require(image->get(AttributeKey<String>(*file)) == "fallback.tx",
            "authored asset path fallback was not used");

    SceneObject* material = context.createSceneObject("DwaBaseMaterial", "/test/material");
    const Attribute* interpolation =
        material->getSceneClass().getAttribute("iridescence_interpolations");
    require(interpolation && interpolation->getType() == TYPE_INT_VECTOR,
            "DwaBaseMaterial interpolation attribute unavailable");
    material->beginUpdate();
    ValueConverter::setAttribute(material, interpolation, VtValue(TfToken("linear")));
    material->endUpdate();
    const IntVector& values = material->get(AttributeKey<IntVector>(*interpolation));
    require(!values.empty(), "interpolation conversion produced an empty vector");
    for (Int value : values) require(value == 1, "linear interpolation conversion was incorrect");

    material->beginUpdate();
    ValueConverter::setAttribute(material, interpolation, VtValue(TfToken("hermite")));
    material->endUpdate();
    for (Int value : material->get(AttributeKey<IntVector>(*interpolation))) {
        require(value == 4, "Houdini hermite interpolation conversion was incorrect");
    }

    material->beginUpdate();
    ValueConverter::setAttribute(material, interpolation, VtValue(std::string("catmull-rom")));
    material->endUpdate();
    for (Int value : material->get(AttributeKey<IntVector>(*interpolation))) {
        require(value == 5, "string interpolation conversion was incorrect");
    }
}

void testRampPointCount()
{
    SceneContext context;
    context.setProxyModeEnabled(true);

    // Every point needs an interpolation, whatever the default count is
    SceneObject* ramp = context.createSceneObject("RampMap", "/test/ramp");
    const Attribute* positions = ramp->getSceneClass().getAttribute("positions");
    const Attribute* interpolations = ramp->getSceneClass().getAttribute("interpolations");
    for (size_t count : { 2, 7 }) {
        ramp->beginUpdate();
        ValueConverter::setAttribute(ramp, positions, VtValue(VtFloatArray(count, 0.5f)));
        ValueConverter::setAttribute(ramp, interpolations, VtValue(TfToken("linear")));
        ramp->endUpdate();
        require(ramp->get(AttributeKey<IntVector>(*interpolations)) == IntVector(count, 1),
                "ramp interpolation count does not match its points");
    }

    // A class with several ramps must use the matching one
    SceneObject* toon = context.createSceneObject("HairToonMaterial", "/test/toon");
    const SceneClass& toonClass = toon->getSceneClass();
    const Attribute* second = toonClass.getAttribute("specular_2_interpolations");
    toon->beginUpdate();
    ValueConverter::setAttribute(toon, toonClass.getAttribute("specular_1_positions"),
                                 VtValue(VtFloatArray(3, 0.5f)));
    ValueConverter::setAttribute(toon, toonClass.getAttribute("specular_2_positions"),
                                 VtValue(VtFloatArray(5, 0.5f)));
    ValueConverter::setAttribute(toon, second, VtValue(TfToken("linear")));
    toon->endUpdate();
    require(toon->get(AttributeKey<IntVector>(*second)).size() == 5,
            "ramp interpolation used the points of another ramp");
}

} // namespace

int main()
{
    try {
        testExplicitColorConfigRefresh();
        testRenderRoute();
        testMeshResolution();
        testReservedAttributeMaps();
        testValueConversions();
        testRampPointCount();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 0;
}
