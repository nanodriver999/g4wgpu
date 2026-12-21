#include "g4wgpu/FlatBoxNavigationWebGpu.hh"
#include "g4wgpu/WebGpuBackend.hh"

#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <vector>

namespace {
using V = g4wgpu::BoxVector3;
using Ray = g4wgpu::BoxRay;
using Boundary = g4wgpu::FlatBoundary;

g4wgpu::FlatBoxScene reference_scene() {
  g4wgpu::FlatBoxScene s;
  s.world = {{100.0, 100.0, 100.0}};
  s.daughters = {
      {11u, {{8.0, 10.0, 12.0}}, {-35.0, 0.0, 0.0}},
      {22u, {{10.0, 8.0, 14.0}}, {25.0, 0.0, 0.0}},
      {33u, {{5.0, 6.0, 7.0}}, {0.0, 0.0, 30.0}}};
  return s;
}

bool equivalent(const Boundary a, const Boundary b,
                const double tolerance = 6.0e-4) {
  return a.kind == b.kind && a.daughter_id == b.daughter_id &&
         std::isfinite(a.distance_mm) &&
         std::fabs(a.distance_mm - b.distance_mm) <=
             tolerance + 5.0e-5 * b.distance_mm;
}

template <class Fn>
bool rejects(Fn&& fn) {
  try {
    fn();
  } catch (const std::invalid_argument&) {
    return true;
  }
  return false;
}

}  // namespace

int main() {
  g4wgpu::WebGpuBackend backend;
  const auto scene = reference_scene();
  std::vector<Ray> rays{
      {{0,0,0}, {1,0,0}},        // enter daughter 22
      {{0,0,0}, {-1,0,0}},       // enter daughter 11
      {{0,0,0}, {0,1,0}},        // world exit
      {{0,0,0}, {0,0,1}},        // enter daughter 33
      {{25,0,0}, {1,0,0}},       // daughter 22 exit
      {{-35,0,0}, {-1,0,0}},    // daughter 11 exit
      {{0,0,30}, {0,0,1}},      // daughter 33 exit
      {{60,0,0}, {-2,0,0}},     // enter daughter 22
      {{-50,30,0}, {1,0,0}},    // world exit
      {{0,0,90}, {0,0,2}},      // world exit
      {{14.0,0,0}, {1,0,0}},    // 1 mm daughter entry
      {{34.0,0,0}, {1,0,0}},    // 1 mm daughter exit
      {{0,0,21}, {0,0,1}},      // daughter 33 entry
      {{0,0,36}, {0,0,1}},      // daughter 33 exit
  };

  // Repeatable non-grazing rays across more than eight GPU workgroups.
  // Positions never touch a daughter surface, apart from seed cases.
  for (int i = 0; i < 1024; ++i) {
    V p;
    if (i % 6 == 0) {
      p = {-35.0 + ((i % 17) - 8) * 0.3,
           ((i % 13) - 6) * 0.3, ((i % 11) - 5) * 0.3};
    } else if (i % 6 == 1) {
      p = {25.0 + ((i % 17) - 8) * 0.3,
           ((i % 13) - 6) * 0.3, ((i % 11) - 5) * 0.3};
    } else if (i % 6 == 2) {
      p = {((i % 11) - 5) * 0.3,
           ((i % 9) - 4) * 0.3, 30.0 + ((i % 7) - 3) * 0.3};
    } else if (i % 6 == 3) {
      p = {0.0, ((i % 17) - 8) * 0.33, 0.0};
    } else if (i % 6 == 4) {
      p = {60.0, ((i % 19) - 9) * 0.3, 0.0};
    } else {
      p = {-60.0, 20.0, ((i % 13) - 6) * 0.3};
    }
    const V d =
        i % 5 == 0 ? V{1,0,0}
      : i % 5 == 1 ? V{-2,0,0}
      : i % 5 == 2 ? V{0,1,0}
      : i % 5 == 3 ? V{0,0,-1}
                   : V{1,0.25,-0.2};
    rays.push_back({p,d});
  }

  // Verify the actual single-dispatch WGSL candidate, NOT only the safe
  // CPU-substituted wrapper. Stable cases should already match the f64
  // reference without requiring CPU repair.
  if (backend.flat_box_fused_pipeline_creations() != 0u) {
    std::cerr << "Fused pipeline should be lazily created\n";
    return EXIT_FAILURE;
  }
  const auto raw = backend.flat_box_fused_candidates_batch(scene, rays);
  if (backend.flat_box_fused_pipeline_creations() != 1u) {
    std::cerr << "Fused pipeline was not compiled exactly once\n";
    return EXIT_FAILURE;
  }
  if (raw.size() != rays.size()) {
    std::cerr << "Raw fused GPU result count mismatch\n";
    return EXIT_FAILURE;
  }
  bool world = false, entry = false, exit = false;
  for (std::size_t i = 0; i < rays.size(); ++i) {
    const Boundary expected = g4wgpu::flat_box_next_boundary_mm(
        scene, rays[i].position_mm, rays[i].direction);
    if (!equivalent(raw[i], expected)) {
      std::cerr << "Raw fused GPU mismatch at ray " << i
                << " distance " << raw[i].distance_mm << "/"
                << expected.distance_mm << " kind "
                << static_cast<unsigned>(raw[i].kind) << "/"
                << static_cast<unsigned>(expected.kind)
                << " daughter " << raw[i].daughter_id << "/"
                << expected.daughter_id << '\n';
      return EXIT_FAILURE;
    }
    world |= raw[i].kind == g4wgpu::FlatBoundaryKind::world_exit;
    entry |= raw[i].kind == g4wgpu::FlatBoundaryKind::daughter_entry;
    exit |= raw[i].kind == g4wgpu::FlatBoundaryKind::daughter_exit;
  }
  if (!world || !entry || !exit) {
    std::cerr << "Raw shader missed a boundary category\n";
    return EXIT_FAILURE;
  }

  g4wgpu::FlatBoxGpuBatchStats stats;
  g4wgpu::FlatBoxStageTimings stages;
  const auto checked = g4wgpu::flat_box_next_boundary_webgpu_fused_batch(
      backend, scene, rays, &stats, 5e-4, 5e-5, &stages);
  const double observations[]{
      stages.cpu_reference_ms, stages.eligibility_ms,
      stages.backend_preflight_ms, stages.staging_ms,
      stages.pipeline_ms, stages.resources_ms, stages.upload_ms,
      stages.submit_ms, stages.readback_ms, stages.decode_ms,
      stages.reconcile_ms, stages.gpu_call_ms, stages.total_ms};
  for (const double duration : observations) {
    if (!std::isfinite(duration) || duration < 0.0) {
      std::cerr << "Invalid fused GPU host-stage timing\n";
      return EXIT_FAILURE;
    }
  }
  if (!(stages.total_ms > 0.0) ||
      stages.gpu_call_ms > stages.total_ms + 0.01) {
    std::cerr << "Fused GPU timing does not enclose GPU call\n";
    return EXIT_FAILURE;
  }
  if (checked.size() != rays.size() ||
      stats.gpu_box_dispatches != 1u ||
      stats.gpu_fused_dispatches != 1u ||
      stats.cpu_reference_fallbacks != 0u) {
    std::cerr << "Fused GPU dispatch/fallback counters mismatch\n";
    return EXIT_FAILURE;
  }
  if (backend.flat_box_fused_pipeline_creations() != 1u) {
    std::cerr << "Validated fused call recompiled the pipeline\n";
    return EXIT_FAILURE;
  }
  for (std::size_t i = 0; i < rays.size(); ++i) {
    if (!equivalent(checked[i], raw[i])) {
      std::cerr << "Validated fused GPU changed stable raw result\n";
      return EXIT_FAILURE;
    }
  }

  // PR #83: same scene reuses both allocation and upload across calls.
  const auto first_scene_stats = backend.flat_box_scene_buffer_stats();
  if (first_scene_stats.buffer_creations != 1u ||
      first_scene_stats.uploads != 1u) {
    std::cerr << "Fused scene was reallocated or uploaded unnecessarily\\n";
    return EXIT_FAILURE;
  }
  const auto repeated = backend.flat_box_fused_candidates_batch(scene, rays);
  const auto repeated_stats = backend.flat_box_scene_buffer_stats();
  if (repeated_stats.buffer_creations != 1u ||
      repeated_stats.uploads != 1u ||
      repeated.size() != raw.size()) {
    std::cerr << "Identical fused scene did not hit cache\\n";
    return EXIT_FAILURE;
  }
  for (std::size_t i = 0; i < raw.size(); ++i) {
    if (!equivalent(repeated[i], raw[i])) {
      std::cerr << "Scene cache reuse changed GPU candidate\\n";
      return EXIT_FAILURE;
    }
  }

  // Mutation with the same descriptor count requires an upload, but not
  // a new allocation. Check raw shader output against the f64 reference.
  auto moved_scene = scene;
  moved_scene.daughters[2].center_mm.z += 2.0;
  const auto moved = backend.flat_box_fused_candidates_batch(
      moved_scene, rays);
  const auto moved_stats = backend.flat_box_scene_buffer_stats();
  if (moved_stats.buffer_creations != 1u ||
      moved_stats.uploads != 2u || moved.size() != rays.size()) {
    std::cerr << "Equal-size scene mutation did not invalidate upload\\n";
    return EXIT_FAILURE;
  }
  for (std::size_t i = 0; i < rays.size(); ++i) {
    if (!equivalent(moved[i], g4wgpu::flat_box_next_boundary_mm(
            moved_scene, rays[i].position_mm, rays[i].direction))) {
      std::cerr << "Scene mutation produced stale GPU descriptors\\n";
      return EXIT_FAILURE;
    }
  }
  // Shrinking the scene changes the binding size and needs a new buffer.
  auto smaller_scene = scene;
  smaller_scene.daughters.pop_back();
  const auto smaller = backend.flat_box_fused_candidates_batch(
      smaller_scene, rays);
  const auto smaller_stats = backend.flat_box_scene_buffer_stats();
  if (smaller_stats.buffer_creations != 2u ||
      smaller_stats.uploads != 3u || smaller.size() != rays.size()) {
    std::cerr << "Resized scene did not reallocate and upload\\n";
    return EXIT_FAILURE;
  }
  for (std::size_t i = 0; i < rays.size(); ++i) {
    if (!equivalent(smaller[i], g4wgpu::flat_box_next_boundary_mm(
            smaller_scene, rays[i].position_mm, rays[i].direction))) {
      std::cerr << "Resized scene returned stale GPU results\\n";
      return EXIT_FAILURE;
    }
  }

  // Restoring the original scene must not reuse descriptors from a
  // different-sized geometry, and the pipeline still stays compiled once.
  const auto restored = backend.flat_box_fused_candidates_batch(scene, rays);
  const auto restored_stats = backend.flat_box_scene_buffer_stats();
  if (restored_stats.buffer_creations != 3u ||
      restored_stats.uploads != 4u ||
      backend.flat_box_fused_pipeline_creations() != 1u ||
      restored.size() != raw.size()) {
    std::cerr << "Restored scene cache or pipeline accounting failed\\n";
    return EXIT_FAILURE;
  }
  for (std::size_t i = 0; i < raw.size(); ++i) {
    if (!equivalent(restored[i], raw[i])) {
      std::cerr << "Restored scene changed GPU candidates\\n";
      return EXIT_FAILURE;
    }
  }

  // A second WebGPU backend must never share GPU resource handles/cache.
  {
    g4wgpu::WebGpuBackend other;
    if (other.flat_box_scene_buffer_stats().buffer_creations != 0u ||
        other.flat_box_scene_buffer_stats().uploads != 0u) {
      std::cerr << "New backend inherited another scene cache\\n";
      return EXIT_FAILURE;
    }
    const auto other_result = other.flat_box_fused_candidates_batch(
        scene, std::vector<Ray>(rays.begin(), rays.begin() + 14));
    if (other_result.size() != 14u ||
        other.flat_box_scene_buffer_stats().buffer_creations != 1u ||
        other.flat_box_scene_buffer_stats().uploads != 1u) {
      std::cerr << "Independent backend scene cache failed\\n";
      return EXIT_FAILURE;
    }
  }

  // PR #84: ray/result allocation capacity is shared by repeated
  // dispatches on this backend, while active bind sizes follow ray count.
  const auto capacity_initial = backend.flat_box_ray_result_buffer_stats();
  if (capacity_initial.capacity_rays != rays.size() ||
      capacity_initial.growths != 1u) {
    std::cerr << "Fused buffers did not allocate initial capacity\\n";
    return EXIT_FAILURE;
  }
  const auto small_raw = backend.flat_box_fused_candidates_batch(
      scene, std::vector<Ray>(rays.begin(), rays.begin() + 14));
  const auto capacity_small = backend.flat_box_ray_result_buffer_stats();
  if (capacity_small.capacity_rays != rays.size() ||
      capacity_small.growths != 1u || small_raw.size() != 14u) {
    std::cerr << "Smaller batch unexpectedly reallocated buffers\\n";
    return EXIT_FAILURE;
  }
  for (std::size_t i = 0; i < small_raw.size(); ++i) {
    if (!equivalent(small_raw[i], raw[i])) {
      std::cerr << "Shrunken dispatch used stale ray/result data\\n";
      return EXIT_FAILURE;
    }
  }
  // Regrow beyond capacity; compare raw WGSL output with CPU f64.
  auto expanded_rays = rays;
  expanded_rays.insert(expanded_rays.end(), rays.begin(),
                       rays.begin() + 512);
  const auto expanded = backend.flat_box_fused_candidates_batch(
      scene, expanded_rays);
  const auto capacity_expanded = backend.flat_box_ray_result_buffer_stats();
  if (capacity_expanded.capacity_rays != expanded_rays.size() ||
      capacity_expanded.growths != 2u ||
      expanded.size() != expanded_rays.size()) {
    std::cerr << "Larger fused batch did not expand capacity\\n";
    return EXIT_FAILURE;
  }
  for (std::size_t i = 0; i < expanded.size(); ++i) {
    if (!equivalent(expanded[i], g4wgpu::flat_box_next_boundary_mm(
            scene, expanded_rays[i].position_mm,
            expanded_rays[i].direction))) {
      std::cerr << "Expanded fused batch differed from CPU f64\\n";
      return EXIT_FAILURE;
    }
  }
  const auto after_shrink = backend.flat_box_fused_candidates_batch(
      scene, {rays.front()});
  const auto capacity_after_shrink =
      backend.flat_box_ray_result_buffer_stats();
  if (after_shrink.size() != 1u ||
      !equivalent(after_shrink.front(), raw.front()) ||
      capacity_after_shrink.capacity_rays != expanded_rays.size() ||
      capacity_after_shrink.growths != 2u ||
      backend.flat_box_fused_pipeline_creations() != 1u) {
    std::cerr << "Fused capacity reuse after expansion regressed\\n";
    return EXIT_FAILURE;
  }
  // Backend isolation: no capacity/counters can be inherited by another.
  {
    g4wgpu::WebGpuBackend separate;
    if (separate.flat_box_ray_result_buffer_stats().capacity_rays != 0u ||
        separate.flat_box_ray_result_buffer_stats().growths != 0u) {
      std::cerr << "Independent backend inherited buffer capacity\\n";
      return EXIT_FAILURE;
    }
    const auto independent = separate.flat_box_fused_candidates_batch(
        scene, {rays.front()});
    if (independent.size() != 1u ||
        !equivalent(independent.front(), raw.front()) ||
        separate.flat_box_ray_result_buffer_stats().capacity_rays != 1u ||
        separate.flat_box_ray_result_buffer_stats().growths != 1u) {
      std::cerr << "Independent fused buffer allocation failed\\n";
      return EXIT_FAILURE;
    }
  }

  // Test the previous multi-dispatch path is still usable and gives
  // equivalent results for the representative subset.
  std::vector<Ray> subset(rays.begin(), rays.begin() + 14);
  g4wgpu::FlatBoxGpuBatchStats old_stats;
  const auto multi = g4wgpu::flat_box_next_boundary_webgpu_batch(
      backend, scene, subset, &old_stats);
  if (old_stats.gpu_box_dispatches < 3u ||
      old_stats.gpu_fused_dispatches != 0u ||
      multi.size() != subset.size()) {
    std::cerr << "Existing multi-dispatch baseline regressed\n";
    return EXIT_FAILURE;
  }
  for (std::size_t i = 0; i < subset.size(); ++i) {
    if (!equivalent(multi[i], checked[i])) {
      std::cerr << "Fused and previous multi-dispatch results differ\n";
      return EXIT_FAILURE;
    }
  }

  // A coordinate 0.000001 mm from the face rounds onto it in f32.
  // With zero tolerance, the safe wrapper must use the f64 reference.
  g4wgpu::FlatBoxScene only_world;
  only_world.world = scene.world;
  const Ray near_face{{99.999999,0,0}, {1,0,0}};
  g4wgpu::FlatBoxGpuBatchStats exact_stats;
  const auto exact = g4wgpu::flat_box_next_boundary_webgpu_fused_batch(
      backend, only_world, {near_face}, &exact_stats, 0.0, 0.0);
  const auto expected = g4wgpu::flat_box_next_boundary_mm(
      only_world, near_face.position_mm, near_face.direction);
  if (exact.size() != 1u || !equivalent(exact[0], expected, 1e-10) ||
      exact_stats.cpu_reference_fallbacks != 1u ||
      exact_stats.gpu_fused_dispatches != 1u) {
    std::cerr << "Fused near-face CPU fallback failed\n";
    return EXIT_FAILURE;
  }

  g4wgpu::FlatBoxGpuBatchStats empty_stats;
  if (!g4wgpu::flat_box_next_boundary_webgpu_fused_batch(
           backend, scene, {}, &empty_stats).empty() ||
      empty_stats.gpu_fused_dispatches != 0u ||
      backend.flat_box_fused_pipeline_creations() != 1u) {
    std::cerr << "Empty fused batch not handled\n";
    return EXIT_FAILURE;
  }

  const double nan = std::numeric_limits<double>::quiet_NaN();
  auto invalid = scene;
  invalid.daughters[1].id = invalid.daughters[0].id;
  if (!rejects([&] {
        (void)g4wgpu::flat_box_next_boundary_webgpu_fused_batch(
            backend, invalid, rays);
      }) ||
      !rejects([&] {
        (void)g4wgpu::flat_box_next_boundary_webgpu_fused_batch(
            backend, scene, {{{101,0,0}, {-1,0,0}}});
      }) ||
      !rejects([&] {
        (void)g4wgpu::flat_box_next_boundary_webgpu_fused_batch(
            backend, scene, {{{nan,0,0}, {1,0,0}}});
      }) ||
      !rejects([&] {
        (void)g4wgpu::flat_box_next_boundary_webgpu_fused_batch(
            backend, scene, {{{0,0,0}, {0,0,0}}});
      }) ||
      !rejects([&] {
        (void)g4wgpu::flat_box_next_boundary_webgpu_fused_batch(
            backend, scene, rays, nullptr, -1.0);
      })) {
    std::cerr << "Invalid fused GPU input was accepted\n";
    return EXIT_FAILURE;
  }

  return EXIT_SUCCESS;
}
