// SPDX-License-Identifier: Apache-2.0

#include <hydramoonray/NullRenderer.h>
#include <hydramoonray/material.h>
#include <hydramoonray/renderDelegate.h>

#include <pxr/imaging/hd/renderIndex.h>
#include <pxr/imaging/hd/sceneDelegate.h>
#include <pxr/imaging/hd/tokens.h>
#include <pxr/usd/sdf/assetPath.h>

#include <algorithm>
#include <array>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

using namespace pxr;
using namespace hdMoonray;
using namespace scene_rdl2::rdl2;

namespace {

const SdfPath materialId("/layers/surface");
const SdfPath textureA("/layers/surface/textureA");
const SdfPath textureB("/layers/surface/textureB");
constexpr std::array<const char*, 3> layer1{
    "layer_1_mask", "layer_1_ior", "layer_1_absorption"
};
constexpr std::array<const char*, 3> layer2{
    "layer_2_mask", "layer_2_ior", "layer_2_absorption"
};

void require(bool condition, const std::string& message)
{
    if (!condition) throw std::runtime_error(message);
}

class Materials final : public HdSceneDelegate {
public:
    explicit Materials(HdRenderIndex* index) : HdSceneDelegate(index, SdfPath("/layers")) {}

    VtValue GetMaterialResource(const SdfPath& id) override
    {
        return id == materialId ? VtValue(networks) : VtValue();
    }

    HdMaterialNetworkMap networks;
};

HdMaterialNetworkMap graph(const SdfPath& first, const SdfPath& second,
                           const std::string& fileA = "layer-a.tx", bool reorder = false)
{
    HdMaterialNetworkMap networks;
    auto& surface = networks.map[HdMaterialTerminalTokens->surface];
    // Hydra lists upstream nodes before the terminal.
    for (const SdfPath& path : {textureA, textureB}) {
        if (path == first || path == second) {
            const std::string file = path == textureA ? fileA : "layer-b.tx";
            surface.nodes.push_back(
                {path, TfToken("UsdUVTexture"), {{TfToken("file"), VtValue(SdfAssetPath(file, file))}}});
        }
    }
    if (reorder) std::reverse(surface.nodes.begin(), surface.nodes.end());

    HdMaterialNode terminal{materialId, TfToken("DwaBaseMaterial"), {}};
    if (!first.IsEmpty() || !second.IsEmpty()) {
        terminal.parameters[TfToken("physical_layers")] = VtValue(true);
    }
    surface.nodes.push_back(terminal);
    networks.terminals.push_back(materialId);

    const auto connect = [&](const SdfPath& source, const std::array<const char*, 3>& slots) {
        if (source.IsEmpty()) return;
        for (const char* slot : slots) {
            surface.relationships.push_back({source, TfToken("rgb"), materialId, TfToken(slot)});
        }
    };
    connect(first, layer1);
    connect(second, layer2);
    if (reorder) std::reverse(surface.relationships.begin(), surface.relationships.end());
    return networks;
}

void syncMaterial(Materials& materials, HdMoonray_RenderDelegate& delegate, HdDirtyBits bits)
{
    auto* material = materials.GetRenderIndex().GetSprim(HdPrimTypeTokens->material, materialId);
    require(material != nullptr, "Hydra material sprim missing");
    material->Sync(&materials, delegate.GetRenderParam(), &bits);
    require(bits == HdMaterial::Clean, "material Sync did not consume dirty bits");
}

void checkLayer(const SceneObject& material, const std::array<const char*, 3>& slots,
                const SceneObject* texture, bool changed)
{
    for (const char* slot : slots) {
        const auto* attr = material.getSceneClass().getAttribute(slot);
        require(attr->isBindable(), std::string(slot) + " is not bindable");
        require(material.getBinding(*attr) == texture, std::string(slot) + " has the wrong binding");
        require(material.hasBindingChanged(attr) == changed, std::string(slot) + " has the wrong binding dirty flag");
    }
}

bool resetFlags(SceneObject& material, SceneObject* a = nullptr, SceneObject* b = nullptr)
{
    UpdateHelper updates;
    const bool dirtyBindings = material.updatePrep(updates, 0) && material.bindingTreeChanged();
    if (a) a->resetUpdate();
    if (b) b->resetUpdate();
    material.resetUpdate();
    return dirtyBindings;
}

} // namespace

int main()
{
    try {
        auto* backend = new NullRenderer;
        HdMoonray_RenderDelegate delegate(backend);
        std::unique_ptr<HdRenderIndex> index(HdRenderIndex::New(&delegate, {}));
        require(bool(index), "cannot create render index");
        Materials materials(index.get());
        index->InsertSprim(HdPrimTypeTokens->material, &materials, materialId);

        materials.networks = graph({}, {});
        syncMaterial(materials, delegate, HdMaterial::AllDirty);
        MoonrayAssignment assignment;
        HdMoonray_Material::assign(assignment, materialId, delegate, &materials);
        auto* material = assignment.material.sceneObject();
        require(material && material->getSceneClass().getName() == "DwaBaseMaterial",
                "cannot load the DwaBaseMaterial proxy DSO");
        require(!material->get<Bool>("physical_layers"), "physical layers are enabled by default");
        checkLayer(*material, layer1, nullptr, false);
        checkLayer(*material, layer2, nullptr, false);
        resetFlags(*material);
        backend->endUpdate();

        // The geometry is already assigned, so subsequent edits must come from Sync alone.
        materials.networks = graph(textureA, textureB);
        syncMaterial(materials, delegate, HdMaterial::DirtyResource);
        auto* a = delegate.scene().get(textureA);
        auto* b = delegate.scene().get(textureB);
        require(a && b && a != b, "added texture nodes were not imported");
        require(backend->isUpdateActive(), "adding layers did not mark a renderer update");
        require(material->get<Bool>("physical_layers"), "physical layers did not enable");
        checkLayer(*material, layer1, a, true);
        checkLayer(*material, layer2, b, true);
        resetFlags(*material, a, b);

        // Graph ordering is immaterial, while a swap of the fixed slot targets is an edit.
        materials.networks = graph(textureA, textureB, "layer-a.tx", true);
        syncMaterial(materials, delegate, HdMaterial::DirtyResource);
        checkLayer(*material, layer1, a, false);
        checkLayer(*material, layer2, b, false);
        resetFlags(*material, a, b);

        materials.networks = graph(textureB, textureA);
        syncMaterial(materials, delegate, HdMaterial::DirtyResource);
        checkLayer(*material, layer1, b, true);
        checkLayer(*material, layer2, a, true);
        resetFlags(*material, a, b);

        materials.networks = graph(textureA, textureA);
        syncMaterial(materials, delegate, HdMaterial::DirtyResource);
        checkLayer(*material, layer1, a, true);
        checkLayer(*material, layer2, a, false);
        resetFlags(*material, a, b);

        backend->endUpdate();
        materials.networks = graph(textureA, textureA, "layer-a-edited.tx");
        syncMaterial(materials, delegate, HdMaterial::DirtyResource);
        require(backend->isUpdateActive(), "retexturing did not mark a renderer update");
        const auto* file = a->getSceneClass().getAttribute("file");
        require(a->get<String>("file") == "layer-a-edited.tx" && a->hasChanged(file),
                "retexturing did not update the existing map file");
        checkLayer(*material, layer1, a, false);
        checkLayer(*material, layer2, a, false);
        require(resetFlags(*material, a, b), "dirty texture did not reach material update preparation");

        materials.networks = graph({}, textureA);
        auto& surface = materials.networks.map.at(HdMaterialTerminalTokens->surface);
        surface.nodes.back().parameters[TfToken("layer_1_mask")] = VtValue(0.25f);
        syncMaterial(materials, delegate, HdMaterial::DirtyResource);
        checkLayer(*material, layer1, nullptr, true);
        checkLayer(*material, layer2, a, false);
        require(material->get<Float>("layer_1_mask") == 0.25f, "removed map did not expose the authored mask");
        resetFlags(*material, a);

        materials.networks = graph({}, {});
        syncMaterial(materials, delegate, HdMaterial::DirtyResource);
        checkLayer(*material, layer1, nullptr, false);
        checkLayer(*material, layer2, nullptr, true);
        const auto* mask = material->getSceneClass().getAttribute("layer_1_mask");
        require(material->get<Float>("layer_1_mask") == mask->getDefaultValue<Float>() && material->hasChanged(mask),
                "graph reset retained the authored mask");
        require(!material->get<Bool>("physical_layers"), "graph reset retained the physical layers toggle");
        resetFlags(*material);

        materials.networks = graph(textureA, textureB);
        syncMaterial(materials, delegate, HdMaterial::DirtyResource);
        resetFlags(*material, a, b);
        index->RemoveSprim(HdPrimTypeTokens->material, materialId);
        require(index->GetSprim(HdPrimTypeTokens->material, materialId) == nullptr,
                "material sprim survived removal");
        HdMoonray_Material::assign(assignment, SdfPath(), delegate, &materials);
        const auto fallback = delegate.scene().defaultMaterial();
        require(fallback.isValid() && assignment.material.sceneObject() == fallback.sceneObject(),
                "clearing the material path kept the deleted material assigned");

        materials.networks = graph({}, {});
        index->InsertSprim(HdPrimTypeTokens->material, &materials, materialId);
        syncMaterial(materials, delegate, HdMaterial::AllDirty);
        HdMoonray_Material::assign(assignment, materialId, delegate, &materials);
        auto* recreated = assignment.material.sceneObject();
        require(recreated && recreated->getSceneClass().getName() == "DwaBaseMaterial",
                "cannot assign recreated DwaBaseMaterial");
        require(!recreated->get<Bool>("physical_layers"), "recreated material retained its old layer toggle");
        checkLayer(*recreated, layer1, nullptr, recreated == material);
        checkLayer(*recreated, layer2, nullptr, recreated == material);
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 0;
}
