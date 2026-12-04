#pragma once

// Deterministic graphical & performance benchmark mode for Skate 3 Recomp.
//
// Drives the guest camera (ViewCamera::SetViewMatrix takeover), world culling
// (WorldPresEntityOptimesh), and world streaming focus (MoveStreamFocus)
// through a fixed sequence of scenes (built-in University District tour or a
// user-supplied TOML script), waits for world streaming and async decode
// workers to settle at each scene, captures clean cross-platform guest-output
// PNG screenshots at exact mathematical camera checkpoints (optionally paired
// Native vs Emulated A/B captures), and writes per-scene & aggregate
// performance summaries (summary.json, summary.txt, frames.csv).
//
// Also supports live scene-pose locking (previewing any scene in place for
// shader/material debugging) and in-game waypoint authoring from the F12
// Native Render Debug dialog.

#include <cstdint>
#include <functional>
#include <string>

#include <rex/ui/imgui_dialog.h>

namespace skate3::native_scene {
struct FrameScene;
}

namespace skate3::benchmark {

struct RenderFrameMetrics {
  double render_ms = 0.0;
  double items_ms = 0.0;
  double shadow_ms = 0.0;
  double pre_ms = 0.0;
  double tail_ms = 0.0;
  uint32_t scene_items = 0;
  uint32_t drawn_items = 0;
  uint32_t shadow_draws = 0;
  uint32_t drawn_2d = 0;
  uint32_t output_width = 0;
  uint32_t output_height = 0;
};

// Called once during early boot (before profile / demo_path setup). Records
// whether --skate3_benchmark=true was requested on startup so the demo-path
// auto-boot automation can bring the game straight into University gameplay.
void LatchBootState();
bool AutoBootRequested();

// Register the host app's clean shutdown callback (used when
// --skate3_benchmark_exit=true finishes a run).
void SetExitCallback(std::function<void()> callback);

// True whenever the benchmark currently owns the camera (either an active
// run or a live scene-preview lock). Used by input gating, camera takeover,
// cull recentering, and streaming focus takeover.
bool CameraOverrideActive();

// True when the benchmark is actively running (not merely previewing a pose).
bool IsRunning();

// Fills out_pos[3] with the benchmark's target camera world position when
// CameraOverrideActive() is true. Consumed by MoveStreamFocus and
// WorldPresEntityOptimesh hooks.
bool GetCameraOverridePos(float out_pos[3]);

// Fills out_view[16] (row-vector view matrix, host endianness) and out_pos[3]
// when CameraOverrideActive() is true.
bool GetCameraOverrideView(float out_view[16], float out_pos[3]);

// Fills out_world[16] (camera-to-world Matrix44Affine = Inverse(override_view),
// host endianness) when CameraOverrideActive() is true. Consumed by
// Sk8::CameraPresentation::GetMatrix / GetMatrixPrevious so CSM cascades,
// AntiFrustum occlusion culling, LivingWorld opacity fade, particles, crowds,
// and all stream focuses follow the benchmark camera.
bool GetCameraOverrideWorld(float out_world[16]);

// Called from the MoveStreamFocus / tStreamFocus gather hooks to report
// live streaming residency for world (type 0) and detail (type 2) streams.
void ReportStreamFocusStatus(uint32_t focus_type, uint32_t desc_total,
                             uint32_t desc_loaded, float fx, float fy,
                             float fz);

// Called every guest frame (both Native and Emulated modes) from OnFrameEnd
// in skate3_native_render.cpp. Drives the benchmark state machine, records
// per-frame timings, triggers exact-checkpoint screenshots, and handles A/B
// parity toggling.
void OnGuestFrame(uint64_t frame_index, size_t mesh_count, bool shadow_ready);

// Called on the guest render thread from BuildFrameScene (Native mode) right
// before UpdateFreecam. Records the live camera pose (for authoring) and, if
// the benchmark owns the camera, writes scene.view_proj / scene.proj /
// scene.cam_pos and returns true (bypassing interactive freecam).
bool UpdateSceneCamera(skate3::native_scene::FrameScene& scene,
                       const float cam_view[16], double now_s);

// Called from ViewCamera::SetViewMatrix (sub_82802A00) when Native scene
// builds are inactive (pure Emulated mode) so the benchmark can still seed
// its camera basis/projection from the guest camera and apply its override.
void ObserveGuestViewCamera(const float cam_view[16], const float cam_proj[16]);

// Called from the GPU render thread at the end of RenderScene to report
// native renderer timings, draw counts, and output dimensions.
void RecordRenderMetrics(const RenderFrameMetrics& metrics);

// Also lets interactive freecam publish its live pose so the F12 authoring
// panel shows exact drone coordinates even when freecam is active.
void ObserveLivePose(const float pos[3], double yaw_rad, double pitch_rad,
                     double zoom);

struct WorldSwitchRequest {
  uint64_t world_key = 0;
  std::string locator;
  float pos[3] = {};
};

// Called from Sk8::GameModule::DoGameUpdate (main simulation thread) to report
// the active world/district key (GameInfo + 40) and pop any pending cross-
// district teleport request to dispatch through cTeleportManager.
void ReportCurrentWorld(uint64_t world_key, const char* loc_name);
bool ConsumeWorldSwitchRequest(WorldSwitchRequest& out);
void RequestWorldSwitch(const std::string& world_id);

// User actions (callable from UI thread, hotkeys, or CLI).
void Start();
void Stop();
void Toggle();
void StartPreview(size_t scene_index, float t);
void StopPreview();

// Draws the Benchmark collapsible section inside the F12 Native Render Debug
// dialog.
void DrawDebugDialogSection();

// Compact translucent corner HUD overlay displayed while a benchmark run or
// scene preview is active (when skate3_benchmark_hud is enabled). Never
// appears in captured screenshots because captures read the clean guest
// output framebuffer directly.
class BenchmarkHudOverlay final : public rex::ui::ImGuiDialog {
 public:
  explicit BenchmarkHudOverlay(rex::ui::ImGuiDrawer* drawer)
      : ImGuiDialog(drawer) {}

 protected:
  bool WantsContinuousRepaint() const override { return false; }
  void OnDraw(ImGuiIO& io) override;
};

}  // namespace skate3::benchmark
