#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

#include "g4wgpu/BoxGeometry.hh"
#include "g4wgpu/FlatBoxNavigation.hh"
#include "g4wgpu/FlatBoxStageTimings.hh"
#include "g4wgpu/OrbGeometry.hh"
#include "g4wgpu/TubsGeometry.hh"
#include "g4wgpu/ComputeBackend.hh"
#include "g4wgpu/PhysicsBackend.hh"

namespace g4wgpu {

// Identity of the *selected* WebGPU adapter, not a Vulkan inventory probe.
// Snapshot is captured at backend initialization.
struct WebGpuAdapterInfo {
  std::string device;
  std::string description;
  std::string backend;
  std::string adapter_type;
};

// Per-backend counters for the experimental fused Box scene cache.
// They measure allocation/upload behavior, not elapsed GPU time.
struct FlatBoxSceneBufferStats {
  std::size_t buffer_creations = 0;
  std::size_t uploads = 0;
};

// Per-backend experimental fused Box ray/result buffer capacity accounting.
struct FlatBoxRayResultBufferStats {
  std::size_t capacity_rays = 0;
  std::size_t growths = 0;
};

class WebGpuBackend final : public ComputeBackend, public PhysicsBackend {
 public:
  WebGpuBackend();
  ~WebGpuBackend() override;

  WebGpuBackend(const WebGpuBackend&) = delete;
  WebGpuBackend& operator=(const WebGpuBackend&) = delete;
  WebGpuBackend(WebGpuBackend&&) noexcept;
  WebGpuBackend& operator=(WebGpuBackend&&) noexcept;

  [[nodiscard]] std::string_view name() const noexcept override;

  [[nodiscard]] const WebGpuAdapterInfo& adapter_info() const noexcept;

  void axpy(double a, const std::vector<double>& x,
            std::vector<double>& y) override;

  void advance_positions(TrackBatch& tracks, double dt) override;

  // Raw, standalone single-dispatch Box-world/daughter candidate selection.
  // f64 caller/scene validation is still performed; the result is advisory
  // and MUST be compared with the CPU reference before any transport use.
  // Bounded prototype: <=8192 rays and <=64 daughters per call.
  std::vector<FlatBoundary> flat_box_fused_candidates_batch(
      const FlatBoxScene& scene, const std::vector<BoxRay>& rays,
      FlatBoxStageTimings* timings = nullptr);

  // Experimental diagnostic: count successful WGSL pipeline creations.
  // After the first nonempty fused batch, repeated calls must reuse it.
  [[nodiscard]] std::size_t
  flat_box_fused_pipeline_creations() const noexcept;

  [[nodiscard]] FlatBoxSceneBufferStats
  flat_box_scene_buffer_stats() const noexcept;

  [[nodiscard]] FlatBoxRayResultBufferStats
  flat_box_ray_result_buffer_stats() const noexcept;

  // Experimental standalone Box ray-entry kernel: the result is advisory
  // and is never promoted into Geant4 navigation without further validation.
  std::vector<double> box_distance_to_in_batch(
      const AxisAlignedBox& box, const std::vector<BoxRay>& rays);

  // Experimental standalone Box exit distance. Points must be on/inside
  // the Box; Geant4 CPU navigation remains authoritative.
  std::vector<double> box_distance_to_out_batch(
      const AxisAlignedBox& box, const std::vector<BoxRay>& rays);

  // Experimental Box safety kernels: use only positions (not ray
  // directions), return conservative distances in mm, and never
  // replace Geant4's authoritative geometry navigation.
  std::vector<double> box_safety_to_in_batch(
      const AxisAlignedBox& box,
      const std::vector<BoxVector3>& positions);
  std::vector<double> box_safety_to_out_batch(
      const AxisAlignedBox& box,
      const std::vector<BoxVector3>& positions);

  // Experimental Orb radial safety kernels. CPU Geant4 navigation remains
  // authoritative. Results are millimeters with f32 GPU precision.
  std::vector<double> orb_safety_to_in_batch(
      const PortableOrb& orb,
      const std::vector<OrbVector3>& positions);
  std::vector<double> orb_safety_to_out_batch(
      const PortableOrb& orb,
      const std::vector<OrbVector3>& positions);

  // Experimental full-azimuth solid Tubs safety; CPU navigation owns truth.
  std::vector<double> tubs_safety_to_in_batch(
      const PortableSolidTubs& tubs,
      const std::vector<TubsVector3>& positions);
  std::vector<double> tubs_safety_to_out_batch(
      const PortableSolidTubs& tubs,
      const std::vector<TubsVector3>& positions);

  // Experimental full-azimuth solid Tubs entry distances (mm).
  // A miss is infinity; Geant4 CPU navigation remains authoritative.
  std::vector<double> tubs_distance_to_in_batch(
      const PortableSolidTubs& tubs, const std::vector<TubsRay>& rays);

  // Experimental full-azimuth solid Tubs exit distance (mm).
  // Origin must be inside/on Tubs, not merely its enclosing Box.
  // This does not replace the Geant4 navigator or CPU fallback.
  std::vector<double> tubs_distance_to_out_batch(
      const PortableSolidTubs& tubs, const std::vector<TubsRay>& rays);

  // Standalone, non-authoritative full-sphere ray entry distances in mm.
  // A miss is positive infinity; GPU f32 rounding is tested vs CPU f64.
  std::vector<double> orb_distance_to_in_batch(
      const PortableOrb& orb, const std::vector<OrbRay>& rays);

  // Experimental full-sphere exit distance (mm). Ray origins must be on
  // or inside Orb, not merely inside its bounding Box.
  std::vector<double> orb_distance_to_out_batch(
      const PortableOrb& orb, const std::vector<OrbRay>& rays);

  std::vector<KleinNishinaSample> sample_klein_nishina_batch(
      const std::vector<double>& incident_gamma_energy_mev,
      std::vector<RngAddress>& rng,
      std::uint32_t max_iterations = 1000u) override;

  std::vector<GammaInteractionSample>
  sample_gamma_process_competition_batch(
      const std::vector<GammaProcessCrossSections>& cross_sections,
      std::vector<RngAddress>& rng) override;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace g4wgpu
