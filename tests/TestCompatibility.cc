// SPDX-License-Identifier: Apache-2.0

#include <hydramoonray/ColorManagement.h>
#include <hydramoonray/MoonraySceneIndexPlugin.h>
#include <hydramoonray/NullRenderer.h>
#include <hydramoonray/ValueConverter.h>
#include <hydramoonray/mesh.h>
#include <hydramoonray/renderDelegate.h>
#include <hydramoonray/renderPass.h>
#include <hydramoonray/shader_utils.h>

#include <pxr/imaging/hd/meshSchema.h>
#include <pxr/imaging/hd/materialNodeParameterSchema.h>
#include <pxr/imaging/hd/materialNodeSchema.h>
#include <pxr/imaging/hd/retainedDataSource.h>
#include <pxr/imaging/hd/retainedSceneIndex.h>
#include <pxr/imaging/hdsi/implicitSurfaceSceneIndex.h>
#include <pxr/usd/sdf/assetPath.h>
#include <pxr/usd/usdShade/material.h>
#include <pxr/usd/usdShade/shader.h>
#include <pxr/usdImaging/usdImaging/stageSceneIndex.h>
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

void testMaterialXFileColorSpace()
{
    const SdfPath materialId("/mat");
    const TfToken preferred("moonray"), other("mtlx"), file("file");
    const TfToken empty, raw("raw"), named("srgb_texture");
    HdMaterialNode node;
    node.path = SdfPath("nested/paint");
    node.identifier = TfToken("ND_hextiledimage_color3");
    node.parameters[file] = VtValue(SdfAssetPath("paint.tx"));

    const auto makeShader = [&](const TfToken& id, const TfToken& space, const char* filename,
                                const char* resolved = "") {
        const auto parameter = HdMaterialNodeParameterSchema::Builder()
            .SetColorSpace(HdRetainedTypedSampledDataSource<TfToken>::New(space))
            .SetValue(HdRetainedTypedSampledDataSource<SdfAssetPath>::New(SdfAssetPath(filename, resolved)))
            .Build();
        return HdMaterialNodeSchema::Builder()
            .SetNodeIdentifier(HdRetainedTypedSampledDataSource<TfToken>::New(id))
            .SetParameters(HdRetainedContainerDataSource::New(file, parameter))
            .Build();
    };
    const auto network = [](const TfToken& path, const HdContainerDataSourceHandle& shader) {
        return HdMaterialNetworkSchema::Builder()
            .SetNodes(HdRetainedContainerDataSource::New(path, shader))
            .Build();
    };
    const TfToken relative("nested/paint"), absolute("/mat/nested/paint");
    const auto from = [&](const HdContainerDataSourceHandle& first,
                          const HdContainerDataSourceHandle& second) {
        const HdMaterialSchema schema(HdRetainedContainerDataSource::New(other, second, preferred, first));
        return materialXFileColorSpace(schema, materialId, node, preferred);
    };
    const auto noOpinion = network(relative, makeShader(node.identifier, empty, "paint.tx"));
    const auto rawFile = network(absolute, makeShader(node.identifier, raw, "paint.tx"));
    const auto namedFile = network(relative, makeShader(node.identifier, named, "paint.tx"));
    require(from(noOpinion, rawFile) == raw, "empty context hid authored Raw space");
    node.path = SdfPath(absolute.GetString());
    require(from(namedFile, rawFile) == named, "preferred authored MaterialX file space was ignored");
    require(from(noOpinion, noOpinion).IsEmpty(), "cleared file space reached the shader");
    const auto wrongId = network(relative, makeShader(TfToken("ND_image_color3"), named, "paint.tx"));
    const auto wrongFile = network(relative, makeShader(node.identifier, named, "different.exr"));
    const auto wrongPath = network(TfToken("paint"), makeShader(node.identifier, named, "paint.tx"));
    require(from(noOpinion, wrongId).IsEmpty(), "copied file space from a different shader");
    require(from(noOpinion, wrongFile).IsEmpty(), "copied file space from a different asset");
    require(from(noOpinion, wrongPath).IsEmpty(), "matched a different node by basename");
    node.parameters[file] = VtValue(SdfAssetPath("paint.tx", "/resolved/paint.tx"));
    const auto differentAsset = network(relative, makeShader(node.identifier, raw, "paint.tx", "/other/paint.tx"));
    require(from(noOpinion, differentAsset).IsEmpty(), "copied file space across two resolved assets");
}

void testNativeMaterialXFileColorSpace()
{
    const auto stage = UsdStage::CreateInMemory();
    const SdfPath materialId("/mat");
    const TfToken context("moonray"), file("file");
    HdMaterialNode node;
    node.path = SdfPath("/mat/nested/paint");
    node.identifier = TfToken("ND_hextiledimage_color3");
    const SdfAssetPath asset("paint.exr");
    node.parameters[file] = VtValue(asset);
    const auto material = UsdShadeMaterial::Define(stage, materialId);
    auto shader = UsdShadeShader::Define(stage, node.path);
    shader.CreateIdAttr(VtValue(node.identifier));
    const auto input = shader.CreateInput(file, SdfValueTypeNames->Asset);
    require(input.Set(asset), "could not author test file");
    require(material.CreateSurfaceOutput(context).ConnectToSource(
        shader.CreateOutput(TfToken("out"), SdfValueTypeNames->Color3f)), "could not connect test shader");

    const auto scene = UsdImagingStageSceneIndex::New();
    scene->SetStage(stage);
    struct MaterialDirties final : HdSceneIndexObserver {
        bool dirtied = false;
        void PrimsAdded(const HdSceneIndexBase&, const AddedPrimEntries&) override {}
        void PrimsRemoved(const HdSceneIndexBase&, const RemovedPrimEntries&) override {}
        void PrimsRenamed(const HdSceneIndexBase&, const RenamedPrimEntries&) override {}
        void PrimsDirtied(const HdSceneIndexBase&, const DirtiedPrimEntries& entries) override
        {
            for (const auto& entry : entries) {
                if (entry.primPath == SdfPath("/mat") &&
                    entry.dirtyLocators.Intersects(HdMaterialSchema::GetDefaultLocator())) dirtied = true;
            }
        }
    } observer;
    scene->AddObserver(TfCreateWeakPtr(&observer));
    const auto read = [&]() {
        scene->ApplyPendingUpdates();
        return materialXFileColorSpace(HdMaterialSchema::GetFromParent(scene->GetPrim(materialId).dataSource),
                                      materialId, node, context);
    };
    require(read().IsEmpty(), "absent USD file metadata supplied a color space");
    observer.dirtied = false;
    input.GetAttr().SetColorSpace(TfToken("raw"));
    require(read() == TfToken("raw"), "USD did not carry authored Raw to the MaterialX file");
    require(observer.dirtied, "setting file color space did not dirty the material");
    observer.dirtied = false;
    input.GetAttr().SetColorSpace(TfToken("srgb_texture"));
    require(read() == TfToken("srgb_texture"), "USD file color space edit was lost");
    require(observer.dirtied, "changing file color space did not dirty the material");
    observer.dirtied = false;
    input.GetAttr().ClearColorSpace();
    require(read().IsEmpty(), "clearing USD file space retained the previous choice");
    require(observer.dirtied, "clearing file color space did not dirty the material");
    scene->RemoveObserver(TfCreateWeakPtr(&observer));
}

class TestSceneIndexPlugin : public MoonraySceneIndexPlugin {
public:
    using MoonraySceneIndexPlugin::_AppendSceneIndex;
};

class EditableSidedness : public HdBoolDataSource {
public:
    bool value = true;
    bool GetTypedValue(Time) override { return value; }
    VtValue GetValue(Time) override { return VtValue(value); }
    bool GetContributingSampleTimesForInterval(Time, Time, std::vector<Time>*) override
    {
        return false;
    }
};

class SidednessObserver : public HdSceneIndexObserver {
public:
    SdfPath dirtiedPath;
    void PrimsAdded(const HdSceneIndexBase&, const AddedPrimEntries&) override {}
    void PrimsRemoved(const HdSceneIndexBase&, const RemovedPrimEntries&) override {}
    void PrimsRenamed(const HdSceneIndexBase&, const RenamedPrimEntries&) override {}
    void PrimsDirtied(const HdSceneIndexBase&, const DirtiedPrimEntries& entries) override
    {
        for (const auto& entry : entries) {
            if (entry.dirtyLocators.Intersects(HdMeshSchema::GetDoubleSidedLocator())) {
                dirtiedPath = entry.primPath;
            }
        }
    }
};

void testImplicitSidedness()
{
    const auto source = HdRetainedSceneIndex::New();
    const auto toMesh = HdRetainedTypedSampledDataSource<TfToken>::New(
        HdsiImplicitSurfaceSceneIndexTokens->toMesh);
    const auto args = HdRetainedContainerDataSource::New(
        HdPrimTypeTokens->sphere, toMesh, HdPrimTypeTokens->cube, toMesh,
        HdPrimTypeTokens->cylinder, toMesh, HdPrimTypeTokens->cone, toMesh,
        HdPrimTypeTokens->capsule, toMesh);
    TestSceneIndexPlugin plugin;
    const auto output = plugin._AppendSceneIndex(source, args);
    SidednessObserver observer;
    output->AddObserver(TfCreateWeakPtr(&observer));

    for (const auto& type : {HdPrimTypeTokens->sphere, HdPrimTypeTokens->cube,
                             HdPrimTypeTokens->cylinder, HdPrimTypeTokens->cone,
                             HdPrimTypeTokens->capsule}) {
        const SdfPath path("/" + type.GetString());
        const auto editable = std::make_shared<EditableSidedness>();
        const auto input = HdRetainedContainerDataSource::New(
            HdMeshSchema::GetSchemaToken(),
            HdMeshSchema::Builder().SetDoubleSided(editable).Build());
        auto check = [&](bool expected) {
            const auto prim = output->GetPrim(path);
            require(prim.primType == HdPrimTypeTokens->mesh, "implicit prim was not converted");
            const auto mesh = HdMeshSchema::GetFromParent(prim.dataSource);
            const auto sidedness = mesh.GetDoubleSided();
            const auto indices = mesh.GetTopology().GetFaceVertexIndices();
            require(sidedness && sidedness->GetTypedValue(0) == expected, "wrong generated mesh sidedness");
            require(indices && !indices->GetTypedValue(0).empty(), "generated mesh lost its topology");
        };
        source->AddPrims({{path, type, input}});
        check(true);
        editable->value = false;
        source->DirtyPrims({{path, HdDataSourceLocatorSet{HdMeshSchema::GetDoubleSidedLocator()}}});
        require(observer.dirtiedPath == path, "generated mesh lost sidedness invalidation");
        check(false);
        editable->value = true;
        source->AddPrims({{path, type, HdRetainedContainerDataSource::New()}});
        check(false);
        source->RemovePrims({{path}});
        require(output->GetPrim(path).primType.IsEmpty(), "removed implicit prim survived conversion");
    }

    const SdfPath meshPath("/authoredMesh");
    const auto meshInput = HdRetainedContainerDataSource::New(
        HdMeshSchema::GetSchemaToken(), HdMeshSchema::Builder().SetDoubleSided(
            HdRetainedTypedSampledDataSource<bool>::New(true)).Build());
    source->AddPrims({{meshPath, HdPrimTypeTokens->mesh, meshInput}});
    const auto meshSidedness = HdMeshSchema::GetFromParent(output->GetPrim(meshPath).dataSource).GetDoubleSided();
    require(meshSidedness && meshSidedness->GetTypedValue(0), "authored mesh lost its sidedness");
    output->RemoveObserver(TfCreateWeakPtr(&observer));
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
    require(meshResolutionForDisplayStyle(true, 8, 100) == 1.0f,
            "polygon display refinement changed displacement resolution");
    require(meshResolutionForDisplayStyle(false, 8, 1) == 256.0f,
            "a single face lost its requested refinement");
    require(meshResolutionForDisplayStyle(false, 2, 1000) == 4.0f,
            "moderate refinement changed");
    require(meshResolutionForDisplayStyle(false, 8, 100) == 32.0f,
            "refinement of a sphere is not limited");
    require(meshResolutionForDisplayStyle(false, 8, 1000000) == 2.0f &&
            meshResolutionForDisplayStyle(false, 0, 1000000) == 1.0f,
            "dense subdivision meshes have the wrong resolution");
}

void testBufferedSceneScale()
{
    const TfToken stageScale("stageMetersPerUnit");
    const TfToken scaleOverride("moonray:sceneVariable:scene_scale");
    const std::string alias("moonray:sceneVariable_scene_scale");
    HdRenderSettingsMap initialSettings;
    initialSettings[stageScale] = VtValue(1.0);
    HdMoonray_RenderDelegate delegate(new NullRenderer, initialSettings);
    const auto checkScale = [&](float expected, const char* message) {
        delegate.applySettings();
        const auto& vars = delegate.sceneContext().getSceneVariables();
        require(vars.get(SceneVariables::sSceneScaleKey) == expected, message);
    };

    checkScale(1.0f, "metre stage units did not reach RDL");
    VtDictionary settings;
    settings[scaleOverride.GetString()] = VtValue(0.5f);
    require(delegate.setBufferedRenderSettings(&settings), "buffered override did not invalidate settings");
    checkScale(0.5f, "active prim did not override stage units");
    require(!delegate.setBufferedRenderSettings(&settings), "unchanged override invalidated settings");
    settings[scaleOverride.GetString()] = VtValue(0.25f);
    delegate.setBufferedRenderSettings(&settings);
    checkScale(0.25f, "edited prim scale did not reach RDL");

    delegate.SetRenderSetting(stageScale, VtValue(0.01));
    settings[scaleOverride.GetString()] = VtValue();
    delegate.setBufferedRenderSettings(&settings);
    checkScale(0.01f, "blocked prim scale did not reveal current stage units");

    delegate.SetRenderSetting(TfToken(alias), VtValue(0.75f));
    settings[alias] = VtValue(0.125f);
    delegate.setBufferedRenderSettings(&settings);
    checkScale(0.125f, "buffered alias did not take precedence over the client alias");
    settings.clear();
    delegate.setBufferedRenderSettings(&settings);
    checkScale(0.75f, "cleared prim scale did not reveal the client override");
    settings[scaleOverride.GetString()] = VtValue(0.5f);
    delegate.setBufferedRenderSettings(&settings);
    checkScale(0.5f, "restored prim scale did not reach RDL");
    delegate.setBufferedRenderSettings(nullptr);
    checkScale(0.75f, "deleting the active prim did not restore the client override");
    delegate.SetRenderSetting(stageScale, VtValue(1.0));
    delegate.resetSettingsToDefaults();
    checkScale(1.0f, "reset did not retain the stage units");
    delegate.SetRenderSetting(stageScale, VtValue());
    const auto& schema = delegate.sceneContext().getSceneVariables().getSceneClass();
    checkScale(schema.getAttribute("scene_scale")->getDefaultValue<float>(),
               "removed stage units did not restore the RDL default");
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

void testShaderClassNames()
{
    require(moonrayShaderClass(TfToken("ND_UsdPrimvarReader_float")) == "UsdPrimvarReader_float",
            "MaterialX primvar reader was not translated");
    require(moonrayShaderClass(TfToken("ND_UsdPrimvarReader_integer")) == "UsdPrimvarReader_int",
            "MaterialX integer primvar reader was not translated");
    require(moonrayShaderClass(TfToken("ND_image_color3")) == "ND_image_color3" &&
            moonrayShaderClass(TfToken("DwaBaseMaterial")) == "DwaBaseMaterial",
            "a shader name changed without need");
}

int main()
{
    try {
        testExplicitColorConfigRefresh();
        testMaterialXFileColorSpace();
        testNativeMaterialXFileColorSpace();
        testRenderRoute();
        testImplicitSidedness();
        testBufferedSceneScale();
        testMeshResolution();
        testReservedAttributeMaps();
        testShaderClassNames();
        testValueConversions();
        testRampPointCount();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 0;
}
