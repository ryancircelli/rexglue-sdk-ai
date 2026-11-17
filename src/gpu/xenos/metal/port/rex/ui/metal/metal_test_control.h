#pragma once
namespace rex::gpu::v10 {
class WindowedAppContext;
namespace metal {
// Disabled unless FABLE2_TEST_CONTROL_DIR is set. App-owned test API only.
void StartMetalTestControl(WindowedAppContext* context, Presenter* presenter);
}
}
