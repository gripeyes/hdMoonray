// SPDX-License-Identifier: Apache-2.0

#include <hydramoonray/NullRenderer.h>
#include <hydramoonray/camera.h>
#include <hydramoonray/renderBuffer.h>
#include <hydramoonray/renderDelegate.h>
#include <hydramoonray/renderPass.h>
#include <pxr/imaging/hd/renderIndex.h>
#include <pxr/imaging/hd/renderPassState.h>
#include <pxr/imaging/hd/sceneDelegate.h>
#include <scene_rdl2/scene/rdl2/RenderOutput.h>
#include <pxr/imaging/hd/repr.h>
#include <iostream>
#include <memory>
#include <stdexcept>

using namespace pxr;
using namespace hdMoonray;

namespace {
class Backend final : public NullRenderer {
public:
    bool complete = true;
    bool failed = false;
    bool isFrameComplete() const override { return !isUpdateActive() && complete; }
    bool hasFailed() const override { return failed; }
};

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

void testProductOutputs()
{
    HdMoonray_RenderDelegate delegate(new Backend);
    HdRenderSettings::RenderProduct product;
    product.name = TfToken("first.exr");
    HdRenderSettings::RenderProduct::RenderVar var;
    var.sourceType = HdAovTokens->primvars;
    var.sourceName = HdAovTokens->instanceId.GetString();
    HdMoonray_RenderVar first;
    HdMoonray_RenderVar second;
    first.setAov(product, var, 0, &delegate);
    second.setAov(product, var, 1, &delegate);
    auto* a = first.renderOutput().renderOutput();
    auto* b = second.renderOutput().renderOutput();
    require(a && b && a != b, "same-source product variables share a render output");
    auto* helper = first.extraOutputs(0).renderOutput();
    require(helper && helper != second.extraOutputs(0).renderOutput(), "product helpers share an output");
    first.finalize();
    second.finalize();
    require(!a->getActive() && !b->getActive() && !helper->getActive(), "finished product left outputs active");

    HdMoonray_RenderVar next;
    product.name = TfToken("next.exr");
    next.setAov(product, var, 0, &delegate);
    require(a->getActive() && a->getFileName() == "next.exr", "next product did not configure its output");
    require(!b->getActive(), "next product activated a removed variable");
}

void testAovRemoval()
{
    auto* backend = new Backend;
    HdMoonray_RenderDelegate delegate(backend);
    std::unique_ptr<HdRenderIndex> index(HdRenderIndex::New(&delegate, {}));
    HdSceneDelegate sceneDelegate(index.get(), SdfPath::AbsoluteRootPath());
    const SdfPath bufferId("/aov");
    index->InsertBprim(HdPrimTypeTokens->renderBuffer, &sceneDelegate, bufferId);
    auto* buffer = dynamic_cast<HdMoonray_RenderBuffer*>(
        index->GetBprim(HdPrimTypeTokens->renderBuffer, bufferId));
    require(buffer, "cannot create render buffer");
    HdDirtyBits bufferBits = HdChangeTracker::Clean;
    buffer->Sync(&sceneDelegate, delegate.GetRenderParam(), &bufferBits);

    HdMoonray_Camera camera(SdfPath("/camera"));
    HdDirtyBits cameraBits = camera.GetInitialDirtyBitsMask();
    camera.Sync(&sceneDelegate, delegate.GetRenderParam(), &cameraBits);
    HdRprimCollection collection(TfToken("geometry"), HdReprSelector(TfToken("smoothHull")));
    HdMoonray_RenderPass pass(index.get(), collection, &delegate);
    auto state = std::make_shared<HdRenderPassState>();
    state->SetCamera(&camera);
    state->SetViewport(GfVec4d(0, 0, 4, 4));
    HdRenderPassAovBinding binding;
    binding.aovName = HdAovTokens->instanceId;
    binding.renderBufferId = bufferId;
    state->SetAovBindings({binding});
    pass.Execute(state, {});

    const auto* output = delegate.sceneContext().getSceneObject("/_outputs/buffers/aov/instanceId")
                             ->asA<scene_rdl2::rdl2::RenderOutput>();
    const auto* helper = delegate.sceneContext().getSceneObject("/_outputs/buffers/aov/instanceIdA")
                             ->asA<scene_rdl2::rdl2::RenderOutput>();
    require(output && output->getActive() && helper && helper->getActive(), "AOVs were never bound");
    state->SetAovBindings({});
    pass.Execute(state, {});
    require(!output->getActive() && !helper->getActive(), "omitted binding left AOVs active");

    state->SetAovBindings({binding});
    pass.Execute(state, {});
    require(output->getActive() && helper->getActive(), "re-added binding did not restore AOVs");
    backend->endUpdate();
    buffer->Finalize(delegate.GetRenderParam());
    require(!output->getActive() && !helper->getActive(), "Finalize left AOVs active");
    require(backend->isUpdateActive(), "Finalize did not schedule an output delta");
}

void testMissingCamera(bool husk, bool mplay)
{
    HdRenderSettingsMap settings;
    if (husk) {
        settings[TfToken("usdFilename")] = VtValue(std::string("scene.usd"));
    } else {
        settings[TfToken("houdini:viewport")] = VtValue(true);
    }
    if (mplay) {
        settings[TfToken("houdini:interactive")] = VtValue(std::string("husk:mplay"));
    }

    auto* backend = new Backend;
    HdMoonray_RenderDelegate delegate(backend, settings);
    std::unique_ptr<HdRenderIndex> index(HdRenderIndex::New(&delegate, {}));
    HdSceneDelegate sceneDelegate(index.get(), SdfPath::AbsoluteRootPath());
    HdRprimCollection collection(TfToken("geometry"), HdReprSelector(TfToken("smoothHull")));
    HdMoonray_RenderPass pass(index.get(), collection, &delegate);
    auto state = std::make_shared<HdRenderPassState>();
    state->SetViewport(GfVec4d(0, 0, 4, 4));
    backend->beginUpdate();
    pass.Execute(state, {});
    require(pass.IsConverged() == husk, "missing camera used the wrong convergence policy");
    const auto stats = delegate.GetRenderStats();
    const auto error = stats.find("huskErrorStatus");
    require(!husk || (error != stats.end() && error->second.IsHolding<int>() &&
                     error->second.UncheckedGet<int>() == 1), "husk did not receive a camera error");
    require(husk || error == stats.end(), "viewport reported a terminal camera error");
    pass.Execute(state, {});
    require(pass.IsConverged() == husk, "repeated missing camera changed convergence");

    HdMoonray_Camera camera(SdfPath("/camera"));
    HdDirtyBits cameraBits = camera.GetInitialDirtyBitsMask();
    camera.Sync(&sceneDelegate, delegate.GetRenderParam(), &cameraBits);
    state->SetCamera(&camera);
    if (husk) {
        HdMoonray_RenderPass sibling(index.get(), collection, &delegate);
        sibling.Execute(state, {});
        require(sibling.IsConverged(), "offline sibling pass continued after the terminal camera error");
        require(delegate.GetRenderStats().count("huskErrorStatus"), "sibling pass cleared the camera error");
        return;
    }
    pass.Execute(state, {});
    require(!delegate.GetRenderStats().count("huskErrorStatus"), "valid camera retained the previous error");
    require(!pass.IsConverged(), "recovered camera lost the final image presentation opportunity");
    require(pass.IsConverged(), "camera recovery did not converge");

    state->SetCamera(nullptr);
    pass.Execute(state, {});
    require(pass.IsConverged() == husk, "camera removal used the wrong convergence policy");
}

}

int main()
{
    try {
        testAovRemoval();
        testProductOutputs();
        testMissingCamera(false, false);
        testMissingCamera(true, false);
        testMissingCamera(true, true);
        auto* backend = new Backend;
        HdMoonray_RenderDelegate delegate(backend);
        std::unique_ptr<HdRenderIndex> index(HdRenderIndex::New(&delegate, {}));
        require(bool(index), "cannot create render index");
        HdRprimCollection collection(TfToken("geometry"), HdReprSelector(TfToken("smoothHull")));
        HdMoonray_RenderPass pass(index.get(), collection, &delegate);
        backend->endUpdate();
        require(!pass.IsConverged(), "final image must get a presentation opportunity");
        require(pass.IsConverged(), "completed image must converge on second query");

        // Light Sync's UpdateGuard marks the backend pending after completion.
        // Hydra must see non-convergence before Execute can submit that edit.
        for (int edit = 0; edit < 3; ++edit) {
            backend->beginUpdate();
            require(!pass.IsConverged(), "pending scene edit retained cached convergence");
            require(!pass.IsConverged(), "repeated pending query converged");
            backend->complete = false;
            backend->endUpdate();
            require(!pass.IsConverged(), "new render retained previous completion");
            backend->complete = true;
            require(!pass.IsConverged(), "updated final image lost presentation opportunity");
            require(pass.IsConverged(), "updated completed frame never converged");
            require(pass.IsConverged(), "unchanged completed frame lost convergence");
        }

        backend->failed = true;
        backend->complete = true;
        require(pass.IsConverged(), "terminal renderer failure did not remain converged");
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 0;
}
