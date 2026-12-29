// Copyright 2023-2024 DreamWorks Animation LLC
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "renderSettingsPrim.h"
#include "renderVar.h"

#include <pxr/imaging/hd/renderPass.h>

#include <set>

namespace hdMoonray {

// Select the Hydra buffer path whenever the client owns AOV buffers. Active
// RenderSettings alone selects direct product rendering only for non-Houdini
// clients that did not provide bindings.
bool useRenderPassState(bool hasActiveRenderSettings,
                        bool isHoudini,
                        bool hasAovBindings);

class HdMoonray_RenderDelegate;
class HdMoonray_Camera;

/// RenderPass represents a single render iteration, rendering a view of the
/// scene (the HdRprimCollection) for a specific viewer (the camera/viewport
/// parameters in HdRenderPassState) to the current draw target.

class HdMoonray_RenderPass final: public pxr::HdRenderPass
{
public:
    // constructor. Directly reads data such as the RenderContext from RenderDelegate
    HdMoonray_RenderPass(
        pxr::HdRenderIndex* index,
        const pxr::HdRprimCollection& collection,
        HdMoonray_RenderDelegate* d
    ) : HdRenderPass(index, collection), mRenderDelegate(*d) { }

    ~HdMoonray_RenderPass();

    bool IsConverged() const override;

protected:
    void _Execute(pxr::HdRenderPassStateSharedPtr const& renderPassState,
                  pxr::TfTokenVector const &renderTags) override;

    void _MarkCollectionDirty() override;
    void _Sync() override;

private:
    // update the geometry if the lights, shaders or fields it uses were replaced
    void refreshGeometry();
    void retireRemovedAovBindings(std::set<pxr::SdfPath> currentBufferIds);

    void setupSceneVars(HdMoonray_Camera* camera,
                        int imageWidth, int imageHeight);
    void execFromRenderPassState(const pxr::HdRenderPassStateSharedPtr& renderPassState,
                                 const pxr::TfTokenVector& renderTags,
                                 pxr::HdSceneIndexBaseRefPtr sceneIndex);

    void execFromRenderSettingsPrim(const HdMoonray_RenderSettings* rsprim);
    void renderProduct(const pxr::HdRenderSettings::RenderProduct& product,
                       HdMoonray_Camera& camera);
    void retireProductOutputs();
    // The deep images that husk leaves to the renderer
    void syncDeepProducts();

    void showRenderPass(const pxr::HdRenderPassStateSharedPtr& renderPassState,
                        const pxr::TfTokenVector& renderTags) const;

    HdMoonray_RenderDelegate& mRenderDelegate;
    mutable bool mDeferIsConverged = false;
    bool mWaitingForCamera = false;
    bool mProductRenderComplete = false; 
    unsigned mRenderSettingsVersion = 0;
    std::vector<HdMoonray_RenderVar> mProductOutputs;
    std::set<pxr::SdfPath> mBoundAovBuffers;
    std::vector<HdMoonray_RenderVar> mDeepOutputs;
    pxr::VtValue mDeepProducts;
    mutable bool mDeepWritten = false;
    bool mShown = false;
};

}
