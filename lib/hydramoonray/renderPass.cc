// Copyright 2023-2024 DreamWorks Animation LLC
// SPDX-License-Identifier: Apache-2.0

#include "renderPass.h"
#include "renderBuffer.h"
#include "renderDelegate.h"
#include "geometryBase.h"
#include "volume.h"

#include "camera.h"
#include "tokens.h"

#include <pxr/imaging/hd/renderIndex.h>
#include <pxr/imaging/hd/renderPassState.h>
#include <pxr/imaging/hd/utils.h>

#include <iostream>
#include <chrono>

using namespace pxr;
namespace hdMoonray
{

HdMoonray_RenderPass::~HdMoonray_RenderPass()
{
    retireProductOutputs();
}

bool
HdMoonray_RenderPass::IsConverged() const
{
    if (mRenderDelegate.hasMissingOfflineCamera()) return true;
    if (mWaitingForCamera) return false;

    // Products are rendered inside _Execute(), which decides if they need rendering again.
    if (mProductRenderComplete) {
        return true;
    }

    // Sync may have changed the scene since the last frame completed. Hydra must call
    // _Execute() again to send the change, even if the last image was already final.
    if (mRenderDelegate.renderer().isUpdateActive()) {
        mDeferIsConverged = false;
        return false;
    }

    // This oddness is to work around a Hydra bug that has been reported to pixar.
    // It does not call RenderBuffer::Resolve after IsConverged returns true, so
    // it never shows the last generated image. Fix this by requiring IsConverged()
    // to be called twice to return true and disable the _Execute call between them.
    if (mDeferIsConverged) {
        return true;
    } else {
        mDeferIsConverged = mRenderDelegate.renderer().isFrameComplete();
        if (mDeferIsConverged && !mDeepOutputs.empty() && !mDeepWritten) {
            mDeepWritten = true;
            if (!mRenderDelegate.renderer().hasFailed() && !mRenderDelegate.renderer().writeDeep()) {
                Logger::error("Deep images need the direct renderer. None was written.");
            }
        }
        return false;
    }
}

void
HdMoonray_RenderPass::_MarkCollectionDirty()
{
}

void
HdMoonray_RenderPass::_Sync()
{
}

void
HdMoonray_RenderPass::showRenderPass(const HdRenderPassStateSharedPtr& renderPassState,
                                     const TfTokenVector& renderTags) const
{
    std::cout << "Executing RenderPass" << std::endl;
    std::cout << "  Camera: " << (renderPassState->GetCamera() ? renderPassState->GetCamera()->GetId() : SdfPath()) << std::endl;
    std::cout << "  AOVs: " << std::endl;
    const HdRenderPassAovBindingVector& aovBindings = renderPassState->GetAovBindings();
    for (const HdRenderPassAovBinding& aovBinding : aovBindings) {
        std::cout << "    " << aovBinding.aovName << " -> " << (aovBinding.renderBuffer ? aovBinding.renderBuffer->GetId() : aovBinding.renderBufferId) << std::endl;
        std::cout << "     ";
        for (const auto& entry : aovBinding.aovSettings) {
            std::cout << entry.first << "=" << entry.second << " ";
        }
        std::cout << std::endl;
    }
}

// set up the Moonray scene variables for the pass
// NB this function must be careful not to trigger a scene update if the values are unchanged, 
// since that may cause the render to never terminate.
void
HdMoonray_RenderPass::setupSceneVars(HdMoonray_Camera* camera,
                                     int imageWidth, int imageHeight)
{
    camera->setAsPrimaryCamera(mRenderDelegate, double(imageWidth)/imageHeight); 
    
    // current frame
    double dframe = 0;
    HdSceneIndexBaseRefPtr sceneIndex = GetRenderIndex()->GetTerminalSceneIndex();
    if (sceneIndex) {
       HdUtils::GetCurrentFrame(sceneIndex, &dframe);
    }
    float frame = static_cast<float>(dframe);

    // motion blur
    std::pair<float, float> shutterInterval = camera->getShutterInterval();
    
    rdl2::FloatVector motionSteps(2);
    std::pair<float, float> interval = mRenderDelegate.scene().getTimeSamplingInterval();
    motionSteps[0] = interval.first;
    motionSteps[1] = interval.second;

    const bool motionBlur = mRenderDelegate.options().getEnableMotionBlur() && 
        (motionSteps[0] != motionSteps[1]) &&
        (shutterInterval.first != shutterInterval.second);

    // time sampling interval is needed iff motion blur is enabled
    mRenderDelegate.scene().enableTimeSamplingInterval(motionBlur);

    const rdl2::SceneVariables& sv(mRenderDelegate.sceneContext().getSceneVariables());
    if (frame != sv.get(sv.sFrameKey) ||
        motionSteps != sv.get(sv.sMotionSteps) ||
        motionBlur != sv.get(sv.sEnableMotionBlur) ||
        imageWidth != sv.get(sv.sImageWidth) ||
        imageHeight != sv.get(sv.sImageHeight))
    {
        rdl2::SceneVariables& wsv(mRenderDelegate.acquireSceneContext().getSceneVariables());
        wsv.beginUpdate();
        wsv.set(wsv.sFrameKey, frame);
        wsv.set(wsv.sMotionSteps, motionSteps);
        wsv.set(wsv.sEnableMotionBlur, motionBlur);
        wsv.set(wsv.sImageWidth, imageWidth);
        wsv.set(wsv.sImageHeight, imageHeight);
        wsv.endUpdate();
    }
}

// Execute a render into client-owned buffers for viewport or offline rendering.
// This will be repeatedly called until IsConverged() returns true.
// It must be careful to avoid triggering a scene update if the values are unchanged, 
// since that may cause the render to never terminate.
void
HdMoonray_RenderPass::execFromRenderPassState(const HdRenderPassStateSharedPtr& renderPassState,
                                              const TfTokenVector& renderTags,
                                              HdSceneIndexBaseRefPtr sceneIndex)
{
    if (!mShown && mRenderDelegate.options().getShowRenderPasses() ) {
        showRenderPass(renderPassState, renderTags);
        mShown = true;
    }

    const auto* camera = dynamic_cast<const HdMoonray_Camera*>(renderPassState->GetCamera());
    const bool isHusk = mRenderDelegate.isHusk();
    mWaitingForCamera = !camera || (isHusk && camera->GetId().IsEmpty());
    if (mWaitingForCamera) {
        mDeferIsConverged = false;
        mRenderDelegate.renderer().suspendUpdate();
        if (isHusk && mRenderDelegate.reportMissingOfflineCamera()) {
            Logger::error("MoonRay cannot render without an active camera. Set a valid camera on the render settings.");
        }
        return;
    }

    mRenderDelegate.applySettings();

    // Deal with changes to "purpose"
    mRenderDelegate.setRenderTags(GetRenderIndex(), renderTags);

    const rdl2::SceneContext& sc(mRenderDelegate.sceneContext());
    const rdl2::SceneVariables& sv(sc.getSceneVariables());

    int imageWidth, imageHeight;

    if (renderPassState->GetFraming().IsValid()) {
        const GfRect2i& dw(renderPassState->GetFraming().dataWindow);
        imageWidth = dw.GetWidth();
        imageHeight = dw.GetHeight();
    } else {
         // older clients may use viewport instead of framing
        const GfVec4f& vp = renderPassState->GetViewport();
        imageWidth = vp[2];
        imageHeight = vp[3];
    }

    setupSceneVars(const_cast<HdMoonray_Camera*>(camera), imageWidth, imageHeight);
    

    // AOV bindings
    std::set<SdfPath> boundBufferIds;
    const HdRenderPassAovBindingVector& aovBindings = renderPassState->GetAovBindings();
    for (const HdRenderPassAovBinding& aovBinding : aovBindings) {
        HdBprim* prim = aovBinding.renderBuffer;
        if (!prim && !aovBinding.renderBufferId.IsEmpty()) {
            prim = GetRenderIndex()->GetBprim(HdPrimTypeTokens->renderBuffer, aovBinding.renderBufferId);
        }
        if (auto* buffer = dynamic_cast<HdMoonray_RenderBuffer*>(prim)) {
            buffer->bind(aovBinding, camera);
            boundBufferIds.insert(buffer->GetId());
        }
    }
    retireRemovedAovBindings(std::move(boundBufferIds));
    syncDeepProducts();

    if (mRenderDelegate.renderer().isUpdateActive()) {      
        mDeferIsConverged = false;
        mDeepWritten = false;
    }
    mRenderDelegate.renderer().endUpdate();

    static std::string prevRdlaOutput;
    const std::string& rdlOutput(mRenderDelegate.options().getRdlOutput());
    if (rdlOutput != prevRdlaOutput) {
        prevRdlaOutput = rdlOutput;
        if (not rdlOutput.empty()) {
            rdl2::writeSceneToFile(mRenderDelegate.sceneContext(),
                                   rdlOutput,
                                   false, // deltas
                                   true); // skip defaults
        }
    }
}

void
HdMoonray_RenderPass::syncDeepProducts()
{
    static const TfToken key("delegateRenderProducts"), deep("moonray:deep");
    const VtValue products = mRenderDelegate.isHusk() ? mRenderDelegate.GetRenderSetting(key) : VtValue();
    if (products == mDeepProducts) return;
    mDeepProducts = products;

    mRenderDelegate.scene().beginUpdate();
    for (auto& output : mDeepOutputs) output.finalize();
    mDeepOutputs.clear();
    if (!products.IsHolding<VtArray<HdRenderSettingsMap>>()) return;

    size_t index = 0;
    for (const HdRenderSettingsMap& product : products.UncheckedGet<VtArray<HdRenderSettingsMap>>()) {
        const auto find = [&](const char* name) {
            const auto it = product.find(TfToken(name));
            return it == product.end() ? VtValue() : it->second;
        };
        if (find("productType").GetWithDefault<TfToken>() != deep) continue;
        const VtValue name = find("productName"), variables = find("orderedVars");
        const std::string file = name.IsHolding<TfToken>() ? name.UncheckedGet<TfToken>().GetString()
                                                           : name.GetWithDefault<std::string>();
        if (file.empty() || !variables.IsHolding<VtArray<HdRenderSettingsMap>>()) {
            Logger::error("A deep render product needs a file name and render variables");
            continue;
        }
        const std::string prefix = "/_outputs/deep/" + std::to_string(index++) + "/";
        size_t layer = 0;
        for (const auto& variable : variables.UncheckedGet<VtArray<HdRenderSettingsMap>>()) {
            mDeepOutputs.emplace_back();
            mDeepOutputs.back().setDeep(variable, file, prefix + std::to_string(layer++) + "/", &mRenderDelegate);
        }
    }
}

void
HdMoonray_RenderPass::retireRemovedAovBindings(std::set<SdfPath> currentBufferIds)
{
    for (const SdfPath& id : mBoundAovBuffers) {
        if (currentBufferIds.count(id)) continue;
        // A Bprim may already have been deleted, in which case Finalize retired its outputs.
        if (auto* buffer = dynamic_cast<HdMoonray_RenderBuffer*>(
                GetRenderIndex()->GetBprim(HdPrimTypeTokens->renderBuffer, id))) {
            buffer->unbind();
        }
    }
    mBoundAovBuffers = std::move(currentBufferIds);
}

// Execute a render described by a RenderSettings prim. Used for batch rendering.
// Render buffers are not used : output is written directly to disk by Moonray.
// This function returns when all the products are rendered. IsConverged() will return true after return.
void
HdMoonray_RenderPass::execFromRenderSettingsPrim(const HdMoonray_RenderSettings* rsprim)
{
    std::cout << "Using RenderSettings prim " << rsprim->GetId() << std::endl;
    const HdRenderSettings::RenderProducts& products = rsprim->GetRenderProducts();
    if (products.empty()) {
        retireProductOutputs();
        mProductRenderComplete = true;
        Logger::error("RenderSettings prim ", rsprim->GetId(), " has no products");
        return;
    }

    // Validate every camera before opening any output for this render settings prim.
    std::vector<HdMoonray_Camera*> cameras;
    cameras.reserve(products.size());
    for (const auto& product : products) {
        auto* camera = product.cameraPath.IsEmpty() ? nullptr : dynamic_cast<HdMoonray_Camera*>(
            GetRenderIndex()->GetSprim(HdPrimTypeTokens->camera, product.cameraPath));
        if (!camera) {
            retireProductOutputs();
            if (mRenderDelegate.reportMissingOfflineCamera()) {
                Logger::error("MoonRay cannot render product ", product.name,
                              " without an active camera (camera path: ",
                              product.cameraPath.IsEmpty() ? "<none>" : product.cameraPath.GetText(),
                              "). Set a valid camera on the render product or render settings.");
            }
            mProductRenderComplete = true;
            return;
        }
        cameras.push_back(camera);
    }

    for (size_t i = 0; i < products.size(); ++i) {
        const auto& product = products[i];
        mRenderDelegate.resetSettingsToDefaults();
        mRenderDelegate.setRenderSettings(rsprim->GetNamespacedSettings());
        mRenderDelegate.setRenderSettings(product.namespacedSettings);
        mRenderDelegate.applySettings();
        renderProduct(product, *cameras[i]);
    }
 
    mProductRenderComplete = true;
}

void
HdMoonray_RenderPass::retireProductOutputs()
{
    if (mProductOutputs.empty()) return;

    mRenderDelegate.scene().beginUpdate();
    for (auto& output : mProductOutputs) {
        output.finalize();
    }
    mProductOutputs.clear();
}

void
HdMoonray_RenderPass::renderProduct(const HdRenderSettings::RenderProduct& product,
                                   HdMoonray_Camera& camera)
{
    // Keep the last product's outputs valid through export and retire them
    // when the next product or viewport render is about to be configured.
    retireProductOutputs();
    std::cout << "  Rendering product " << product.name << std::endl;
    // render tags TODO

    // framing
    int imageWidth = product.resolution[0];
    int imageHeight = product.resolution[1];
    std::cout << "    Resolution: " << imageWidth << "x" << imageHeight << std::endl;

    std::cout << "    Camera: " << camera.GetId() << std::endl;

    setupSceneVars(&camera, imageWidth, imageHeight);
    
    // aovs
    std::string outputFile = product.name.GetString();
    mProductOutputs.resize(product.renderVars.size());
    unsigned i = 0;
    for (const HdRenderSettings::RenderProduct::RenderVar& renderVar : product.renderVars) {
        std::cout << "    Var " << renderVar.sourceName << std::endl;
        for (const auto& entry : renderVar.namespacedSettings) {
            std::cout << "      " << entry.first << "=" << entry.second << std::endl;
        }
        mProductOutputs[i].setAov(product, renderVar, i, &mRenderDelegate);
        ++i;
    }

    // execute render   
    if (mRenderDelegate.options().getGenerateOnly()) {
        std::cout << "  Generate Only option enabled, skipping render" << std::endl;
    } else {
        std::cout << "Starting render..." << std::endl;
        Renderer& renderer = mRenderDelegate.renderer();
        renderer.endUpdate();
        while (!renderer.isFrameComplete()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            // The first call may not have been able to send the scene, because the renderer
            // was still connecting or starting. This does nothing once it has been sent.
            renderer.endUpdate();
        }

        if (renderer.hasFailed()) {
            Logger::error("Product ", product.name, " failed: ", renderer.getStatusString());
        } else {
            std::cout << "Product " << product.name << " render complete" << std::endl;
        }
    }
    // write rdl if requested
    std::string rdlOutput = mRenderDelegate.options().getRdlOutput();
    if (!rdlOutput.empty()) {
        // if rdlOutput contains a "$P", replace with product name (ie. filename)
        size_t pos = rdlOutput.find("$P");
        if (pos != std::string::npos) {
            rdlOutput.replace(pos, 2, outputFile);
        }
        rdl2::writeSceneToFile(mRenderDelegate.sceneContext(), rdlOutput, false, true);
        std::cout << "Wrote RDL to " << rdlOutput << std::endl;
    }
}

// The lights or shaders assigned to geometry, and the fields of a volume, can be replaced while the
// geometry does not change, in which case Hydra has no reason to sync the geometry.
// All lights, materials and fields have been synced here.
void
HdMoonray_RenderPass::refreshGeometry()
{
    const bool assignments = mRenderDelegate.scene().consumeAssignmentChanges();
    const bool volumeFields = mRenderDelegate.scene().consumeVolumeFieldChanges();
    if (!assignments && !volumeFields) return;

    HdRenderIndex* index = GetRenderIndex();
    for (const SdfPath& id : index->GetRprimSubtree(SdfPath::AbsoluteRootPath())) {
        // the index only provides const access, but the delegate owns these prims
        HdRprim* rprim = const_cast<HdRprim*>(index->GetRprim(id));
        HdSceneDelegate* sceneDelegate = index->GetSceneDelegateForRprim(id);
        if (volumeFields) {
            if (auto* volume = dynamic_cast<HdMoonray_Volume*>(rprim)) {
                volume->refreshFields(sceneDelegate, mRenderDelegate);
            }
        }
        if (assignments) {
            if (auto* geometry = dynamic_cast<HdMoonray_GeometryBase*>(rprim)) {
                geometry->refreshAssignments(sceneDelegate, mRenderDelegate);
            }
        }
    }
}

bool
useRenderPassState(bool hasActiveRenderSettings, bool isHoudini, bool hasAovBindings)
{
    return !hasActiveRenderSettings || isHoudini || hasAovBindings;
}

void
HdMoonray_RenderPass::_Execute(const HdRenderPassStateSharedPtr& renderPassState,
                               const TfTokenVector& renderTags)
{
    // An offline failure is terminal for this delegate, including sibling passes.
    if (mRenderDelegate.hasMissingOfflineCamera()) return;

    HdSceneIndexBaseRefPtr sceneIndex = GetRenderIndex()->GetTerminalSceneIndex();

    refreshGeometry();

    // Determine if we should use a render settings prim or legacy render settings.
    HdMoonray_RenderSettings* rsprim = nullptr;
    if (sceneIndex) {
        SdfPath rsp;
        if (HdUtils::HasActiveRenderSettingsPrim(sceneIndex, &rsp)) {
            rsprim = dynamic_cast<HdMoonray_RenderSettings*>(
                GetRenderIndex()->GetBprim(HdPrimTypeTokens->renderSettings, rsp));
        }
    }
    // Apply client settings before deciding whether this is an interactive
    // Houdini render. Houdini 22 uses houdini:viewport for this distinction.
    mRenderDelegate.applySettings();

    // An active RenderSettings prim also exists in the Solaris viewport. It
    // must not switch IPR to the one-shot, disk-product batch path: Houdini
    // communicates the active prim's viewport settings through SetRenderSetting.
    // Batch clients still need the active prim's MoonRay settings when they
    // request buffer output, notably deep IDs for Cryptomatte.
    const bool isHoudini = mRenderDelegate.options().isHoudini();
    const bool hasAovBindings = !renderPassState->GetAovBindings().empty();
    const VtDictionary* bufferedSettings = rsprim && !isHoudini && hasAovBindings
        ? &rsprim->GetNamespacedSettings() : nullptr;
    if (mRenderDelegate.setBufferedRenderSettings(bufferedSettings)) {
        mRenderDelegate.applySettings();
    }

    // A client with AOV bindings (including husk) owns the output buffers.
    // Rendering the product directly to disk leaves those buffers unfilled,
    // and the client then saves an all-zero image over MoonRay's output.
    if (useRenderPassState(rsprim != nullptr, isHoudini, hasAovBindings)) {
        retireProductOutputs();
        mProductRenderComplete = false;
        execFromRenderPassState(renderPassState, renderTags, sceneIndex);
        return;
    }

    mWaitingForCamera = false;
    retireRemovedAovBindings({});

    // Offline product renders are one-shot, but any scene or RenderSettings
    // change must clear completion so Hydra can execute the updated product.
    const unsigned renderSettingsVersion = rsprim->getVersion();
    // always reset the flag, or the same change would render the products twice
    const bool productsChanged = rsprim->GetAndResetHasDirtyProducts();
    if (productsChanged || renderSettingsVersion != mRenderSettingsVersion ||
        mRenderDelegate.renderer().isUpdateActive()) {
        mProductRenderComplete = false;
        mRenderSettingsVersion = renderSettingsVersion;
    }
    if (!mProductRenderComplete) {
        execFromRenderSettingsPrim(rsprim);
    }
}

   

}
