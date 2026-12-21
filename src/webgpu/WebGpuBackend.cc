#include "g4wgpu/WebGpuBackend.hh"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "wgpu.h"

namespace g4wgpu {
namespace {

WGPUStringView string_view(const char* value) {
  WGPUStringView view = WGPU_STRING_VIEW_INIT;
  view.data = value;
  view.length = WGPU_STRLEN;
  return view;
}

std::string copy_message(const WGPUStringView message) {
  if (message.data == nullptr) {
    return {};
  }

  if (message.length == WGPU_STRLEN) {
    return std::string(message.data);
  }

  return std::string(message.data, message.length);
}

template <typename State>
void wait_for_callback(WGPUInstance instance, const State& state,
                       const char* operation) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);

  while (!state.done) {
    wgpuInstanceProcessEvents(instance);

    if (std::chrono::steady_clock::now() >= deadline) {
      throw std::runtime_error(
          std::string(operation) + " timed out waiting for WebGPU callback");
    }

    std::this_thread::yield();
  }
}

struct AdapterRequestState {
  bool done = false;
  WGPUAdapter adapter = nullptr;
  std::string error;
};

void on_adapter_request(WGPURequestAdapterStatus status, WGPUAdapter adapter,
                        WGPUStringView message, void* userdata1,
                        void* userdata2) {
  (void)userdata2;
  auto* state = static_cast<AdapterRequestState*>(userdata1);
  state->done = true;

  if (status == WGPURequestAdapterStatus_Success) {
    state->adapter = adapter;
  } else {
    state->error = copy_message(message);
  }
}

struct DeviceRequestState {
  bool done = false;
  WGPUDevice device = nullptr;
  std::string error;
};

void on_device_request(WGPURequestDeviceStatus status, WGPUDevice device,
                       WGPUStringView message, void* userdata1,
                       void* userdata2) {
  (void)userdata2;
  auto* state = static_cast<DeviceRequestState*>(userdata1);
  state->done = true;

  if (status == WGPURequestDeviceStatus_Success) {
    state->device = device;
  } else {
    state->error = copy_message(message);
  }
}

struct BufferMapState {
  bool done = false;
  bool success = false;
  std::string error;
};

void on_buffer_map(WGPUMapAsyncStatus status, WGPUStringView message,
                   void* userdata1, void* userdata2) {
  (void)userdata2;
  auto* state = static_cast<BufferMapState*>(userdata1);
  state->success = status == WGPUMapAsyncStatus_Success;

  if (!state->success) {
    state->error = copy_message(message);
  }

  state->done = true;
}

WGPUShaderModule create_shader_module(
    WGPUDevice device, const char* source,
    const char* label = "g4wgpu_axpy_shader") {
  WGPUShaderSourceWGSL wgsl = WGPU_SHADER_SOURCE_WGSL_INIT;
  wgsl.code = string_view(source);

  WGPUShaderModuleDescriptor descriptor = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
  descriptor.label = string_view(label);
  descriptor.nextInChain = reinterpret_cast<WGPUChainedStruct*>(&wgsl);

  return wgpuDeviceCreateShaderModule(device, &descriptor);
}

WGPUBuffer create_buffer(WGPUDevice device, const char* label,
                         std::uint64_t size, WGPUBufferUsage usage) {
  WGPUBufferDescriptor descriptor = WGPU_BUFFER_DESCRIPTOR_INIT;
  descriptor.label = string_view(label);
  descriptor.size = size;
  descriptor.usage = usage;
  descriptor.mappedAtCreation = WGPU_FALSE;

  return wgpuDeviceCreateBuffer(device, &descriptor);
}

struct AxpyParams {
  float a;
  std::uint32_t count;
  std::uint32_t pad0;
  std::uint32_t pad1;
};

static_assert(sizeof(AxpyParams) == 16);

constexpr const char* kAxpyShader = R"WGSL(
struct Params {
  a: f32,
  count: u32,
  pad0: u32,
  pad1: u32,
}

@group(0) @binding(0)
var<storage, read> x: array<f32>;

@group(0) @binding(1)
var<storage, read_write> y: array<f32>;

@group(0) @binding(2)
var<uniform> params: Params;

@compute @workgroup_size(256)
fn main(@builtin(global_invocation_id) id: vec3<u32>) {
  let i = id.x;
  if (i >= params.count) {
    return;
  }

  y[i] = params.a * x[i] + y[i];
}
)WGSL";


struct GpuBoxRay {
  float px;
  float py;
  float pz;
  float pad0;
  float dx;
  float dy;
  float dz;
  float pad1;
};
static_assert(sizeof(GpuBoxRay) == 32);

struct GpuBoxParams {
  float half_x;
  float half_y;
  float half_z;
  std::uint32_t count;
};
static_assert(sizeof(GpuBoxParams) == 16);

// A read-only standalone Box DistanceToIn experiment. Geant4 navigation
// remains authoritative; invalid f32 inputs are rejected in the C++ adapter.
constexpr const char* kBoxEntryShader = R"WGSL(
struct Ray {
  px: f32,
  py: f32,
  pz: f32,
  pad0: f32,
  dx: f32,
  dy: f32,
  dz: f32,
  pad1: f32,
}

struct Params {
  half_x: f32,
  half_y: f32,
  half_z: f32,
  count: u32,
}

@group(0) @binding(0)
var<storage, read> rays: array<Ray>;

@group(0) @binding(1)
var<storage, read_write> distances: array<f32>;

@group(0) @binding(2)
var<uniform> params: Params;

@compute @workgroup_size(128)
fn main(@builtin(global_invocation_id) id: vec3<u32>) {
  let index = id.x;
  if (index >= params.count) {
    return;
  }

  let ray = rays[index];
  let p = vec3<f32>(ray.px, ray.py, ray.pz);
  let d = vec3<f32>(ray.dx, ray.dy, ray.dz);
  let half = vec3<f32>(
      params.half_x, params.half_y, params.half_z);
  let infinity = bitcast<f32>(0x7f800000u);

  var entry = -infinity;
  var exit = infinity;
  for (var axis = 0u; axis < 3u; axis = axis + 1u) {
    let origin = p[axis];
    let direction = d[axis];
    let extent = half[axis];
    if (direction == 0.0) {
      if (origin < -extent || origin > extent) {
        distances[index] = infinity;
        return;
      }
    } else {
      let a = (-extent - origin) / direction;
      let b = (extent - origin) / direction;
      entry = max(entry, min(a, b));
      exit = min(exit, max(a, b));
      if (entry > exit) {
        distances[index] = infinity;
        return;
      }
    }
  }

  if (exit < 0.0) {
    distances[index] = infinity;
  } else {
    distances[index] = max(0.0, entry);
  }
}

// A second entry point for rays whose origin lies within/on the box.
// The host checks the f64 input against the CPU reference contract before
// any f32 quantization; this shader computes the first outward crossing.
@compute @workgroup_size(128)
fn exit_main(@builtin(global_invocation_id) id: vec3<u32>) {
  let index = id.x;
  if (index >= params.count) {
    return;
  }

  let ray = rays[index];
  let p = vec3<f32>(ray.px, ray.py, ray.pz);
  let d = vec3<f32>(ray.dx, ray.dy, ray.dz);
  let half = vec3<f32>(
      params.half_x, params.half_y, params.half_z);
  let infinity = bitcast<f32>(0x7f800000u);
  var exit_distance = infinity;

  for (var axis = 0u; axis < 3u; axis = axis + 1u) {
    let origin = p[axis];
    let direction = d[axis];
    let extent = half[axis];
    if (direction > 0.0) {
      exit_distance =
          min(exit_distance, (extent - origin) / direction);
    } else if (direction < 0.0) {
      exit_distance =
          min(exit_distance, (-extent - origin) / direction);
    }
  }

  distances[index] = max(0.0, exit_distance);
}

// Conservative inward safety in local millimeters. The CPU Box reference
// uses max(axis clearance, 0), rather than Euclidean corner distance.
@compute @workgroup_size(128)
fn safety_in_main(@builtin(global_invocation_id) id: vec3<u32>) {
  let index = id.x;
  if (index >= params.count) {
    return;
  }
  let ray = rays[index];
  let p = vec3<f32>(ray.px, ray.py, ray.pz);
  let half = vec3<f32>(params.half_x, params.half_y, params.half_z);
  let outside = abs(p) - half;
  distances[index] = max(0.0, max(outside.x, max(outside.y, outside.z)));
}

// Outward safety is the smallest distance to a Box face, clamped to zero
// for points outside/on the Box. No ray direction is needed.
@compute @workgroup_size(128)
fn safety_out_main(@builtin(global_invocation_id) id: vec3<u32>) {
  let index = id.x;
  if (index >= params.count) {
    return;
  }
  let ray = rays[index];
  let p = vec3<f32>(ray.px, ray.py, ray.pz);
  let half = vec3<f32>(params.half_x, params.half_y, params.half_z);
  let inside = half - abs(p);
  distances[index] = max(0.0, min(inside.x, min(inside.y, inside.z)));
}

// Orb safety uses the first parameter component as the radius. The
// staging format is shared with Box, but this is a radial distance.
@compute @workgroup_size(128)
fn orb_safety_in_main(@builtin(global_invocation_id) id: vec3<u32>) {
  let index = id.x;
  if (index >= params.count) {
    return;
  }
  let ray = rays[index];
  let p = vec3<f32>(ray.px, ray.py, ray.pz);
  distances[index] = max(0.0, length(p) - params.half_x);
}

@compute @workgroup_size(128)
fn orb_safety_out_main(@builtin(global_invocation_id) id: vec3<u32>) {
  let index = id.x;
  if (index >= params.count) {
    return;
  }
  let ray = rays[index];
  let p = vec3<f32>(ray.px, ray.py, ray.pz);
  distances[index] = max(0.0, params.half_x - length(p));
}

// Solid full-azimuth cylinder safety, with radius in half_x and half_z
// as axial half-length. This is not a Geant4 navigation replacement.
@compute @workgroup_size(128)
fn tubs_safety_in_main(@builtin(global_invocation_id) id: vec3<u32>) {
  let index = id.x;
  if (index >= params.count) { return; }
  let ray = rays[index];
  let radial = length(vec2<f32>(ray.px, ray.py));
  distances[index] = max(0.0, max(radial - params.half_x,
                                  abs(ray.pz) - params.half_z));
}

@compute @workgroup_size(128)
fn tubs_safety_out_main(@builtin(global_invocation_id) id: vec3<u32>) {
  let index = id.x;
  if (index >= params.count) { return; }
  let ray = rays[index];
  let radial = length(vec2<f32>(ray.px, ray.py));
  distances[index] = max(0.0, min(params.half_x - radial,
                                  params.half_z - abs(ray.pz)));
}


// Entry distance for a solid full-azimuth Tubs (radial cylinder intersected
// with an axial slab). External tangent rays do not enter the interior.
@compute @workgroup_size(128)
fn tubs_entry_main(@builtin(global_invocation_id) id: vec3<u32>) {
  let index = id.x;
  if (index >= params.count) { return; }
  let ray = rays[index];
  let p = vec3<f32>(ray.px, ray.py, ray.pz);
  let d = vec3<f32>(ray.dx, ray.dy, ray.dz);
  let radius = params.half_x;
  let half_z = params.half_z;
  let infinity = bitcast<f32>(0x7f800000u);
  let radial = length(p.xy);
  if (radial <= radius && abs(p.z) <= half_z) {
    distances[index] = 0.0;
    return;
  }
  var entry = -infinity;
  var exit = infinity;
  let a = dot(d.xy, d.xy);
  if (a == 0.0) {
    if (radial > radius) {
      distances[index] = infinity;
      return;
    }
  } else {
    let b = dot(p.xy, d.xy);
    let c = (radial - radius) * (radial + radius);
    let discriminant = b * b - a * c;
    if (discriminant <= 0.0) {
      distances[index] = infinity;
      return;
    }
    let root = sqrt(discriminant);
    let q = -b - select(-root, root, b >= 0.0);
    let t0 = q / a;
    let t1 = c / q;
    entry = min(t0, t1);
    exit = max(t0, t1);
  }
  if (d.z == 0.0) {
    if (abs(p.z) > half_z) {
      distances[index] = infinity;
      return;
    }
  } else {
    let t0 = (-half_z - p.z) / d.z;
    let t1 = (half_z - p.z) / d.z;
    entry = max(entry, min(t0, t1));
    exit = min(exit, max(t0, t1));
  }
  if (exit <= max(0.0, entry)) {
    distances[index] = infinity;
    return;
  }
  distances[index] = max(0.0, entry);
}

// DistanceToOut of a solid full-azimuth Tubs, for inside/on-surface
// origins. We intersect the positive exit root of the radial quadratic
// with the first z end cap. F64 containment is validated on the CPU
// before any f32 staging; this WGSL entry point is non-authoritative.
@compute @workgroup_size(128)
fn tubs_exit_main(@builtin(global_invocation_id) id: vec3<u32>) {
  let index = id.x;
  if (index >= params.count) {
    return;
  }

  let ray = rays[index];
  let p = vec3<f32>(ray.px, ray.py, ray.pz);
  let d = vec3<f32>(ray.dx, ray.dy, ray.dz);
  let radius = params.half_x;
  let half_z = params.half_z;
  let infinity = bitcast<f32>(0x7f800000u);

  var radial_exit = infinity;
  let a = dot(d.xy, d.xy);
  if (a > 0.0) {
    let radial = length(p.xy);
    let b = dot(p.xy, d.xy);
    let c = (radial - radius) * (radial + radius);
    let discriminant = max(0.0, b * b - a * c);
    radial_exit = (-b + sqrt(discriminant)) / a;
  }

  var endcap_exit = infinity;
  if (d.z > 0.0) {
    endcap_exit = (half_z - p.z) / d.z;
  } else if (d.z < 0.0) {
    endcap_exit = (-half_z - p.z) / d.z;
  }
  distances[index] = max(0.0, min(radial_exit, endcap_exit));
}

// Entry ray intersection with a full sphere centered at the local origin.
// Non-grazing external rays use the stable near-root form of the quadratic.
// A tangent does not enter the interior; inside/on-surface starts yield 0.
@compute @workgroup_size(128)
fn orb_entry_main(@builtin(global_invocation_id) id: vec3<u32>) {
  let index = id.x;
  if (index >= params.count) {
    return;
  }

  let ray = rays[index];
  let p = vec3<f32>(ray.px, ray.py, ray.pz);
  let d = vec3<f32>(ray.dx, ray.dy, ray.dz);
  let radius = params.half_x;
  let infinity = bitcast<f32>(0x7f800000u);

  let radial = length(p);
  if (radial <= radius) {
    distances[index] = 0.0;
    return;
  }

  let b = dot(p, d);
  if (b >= 0.0) {
    distances[index] = infinity;
    return;
  }

  let c = (radial - radius) * (radial + radius);
  let discriminant = b * b - c;
  if (discriminant <= 0.0) {
    distances[index] = infinity;
    return;
  }

  distances[index] = c / (-b + sqrt(discriminant));
}

// Exit ray intersection for an origin on/inside a full sphere.
// The host validates the original f64 origin against Orb rather than
// Box bounds before uploading the normalized direction as f32.
@compute @workgroup_size(128)
fn orb_exit_main(@builtin(global_invocation_id) id: vec3<u32>) {
  let index = id.x;
  if (index >= params.count) {
    return;
  }

  let ray = rays[index];
  let p = vec3<f32>(ray.px, ray.py, ray.pz);
  let d = vec3<f32>(ray.dx, ray.dy, ray.dz);
  let radius = params.half_x;

  let radial = length(p);
  let b = dot(p, d);
  let c = (radial - radius) * (radial + radius);
  let discriminant = max(0.0, b * b - c);
  distances[index] = max(0.0, -b + sqrt(discriminant));
}
)WGSL";


struct GpuFlatBox {
  float cx;
  float cy;
  float cz;
  std::uint32_t id;
  float hx;
  float hy;
  float hz;
  float pad;
};
static_assert(sizeof(GpuFlatBox) == 32);

struct GpuFlatResult {
  float distance_mm;
  std::uint32_t kind;
  std::uint32_t daughter_id;
  std::uint32_t pad;
};
static_assert(sizeof(GpuFlatResult) == 16);

struct GpuFlatParams {
  std::uint32_t ray_count;
  std::uint32_t shape_count;
  std::uint32_t pad0;
  std::uint32_t pad1;
};
static_assert(sizeof(GpuFlatParams) == 16);

// The standalone flattened Box-only experiment performs *both* candidate
// distance and next-boundary selection in one shader dispatch. The CPU
// reference still validates every ray and retains final authority.
constexpr const char* kFlatBoxFusedShader = R"WGSL(
struct Ray {
  px: f32,
  py: f32,
  pz: f32,
  pad0: f32,
  dx: f32,
  dy: f32,
  dz: f32,
  pad1: f32,
}

struct Shape {
  cx: f32,
  cy: f32,
  cz: f32,
  id: u32,
  hx: f32,
  hy: f32,
  hz: f32,
  pad: f32,
}

struct Result {
  distance_mm: f32,
  kind: u32,
  daughter_id: u32,
  pad: u32,
}

struct Params {
  ray_count: u32,
  shape_count: u32,
  pad0: u32,
  pad1: u32,
}

@group(0) @binding(0) var<storage, read> rays: array<Ray>;
@group(0) @binding(1) var<storage, read> shapes: array<Shape>;
@group(0) @binding(2) var<storage, read_write> results: array<Result>;
@group(0) @binding(3) var<uniform> params: Params;

fn contains(p: vec3<f32>, h: vec3<f32>) -> bool {
  return all(abs(p) <= h);
}

// Return the first outward crossing of the Box along a unit ray.
fn exit_distance(p: vec3<f32>, d: vec3<f32>, h: vec3<f32>) -> f32 {
  var t = bitcast<f32>(0x7f800000u);
  for (var axis = 0u; axis < 3u; axis = axis + 1u) {
    if (d[axis] > 0.0) {
      t = min(t, (h[axis] - p[axis]) / d[axis]);
    } else if (d[axis] < 0.0) {
      t = min(t, (-h[axis] - p[axis]) / d[axis]);
    }
  }
  return max(0.0, t);
}

fn entry_distance(p: vec3<f32>, d: vec3<f32>, h: vec3<f32>) -> f32 {
  let inf = bitcast<f32>(0x7f800000u);
  var near_t = -inf;
  var far_t = inf;
  for (var axis = 0u; axis < 3u; axis = axis + 1u) {
    if (d[axis] == 0.0) {
      if (p[axis] < -h[axis] || p[axis] > h[axis]) {
        return inf;
      }
    } else {
      let a = (-h[axis] - p[axis]) / d[axis];
      let b = (h[axis] - p[axis]) / d[axis];
      near_t = max(near_t, min(a, b));
      far_t = min(far_t, max(a, b));
      if (near_t > far_t) {
        return inf;
      }
    }
  }
  if (far_t < 0.0) {
    return inf;
  }
  return max(0.0, near_t);
}

@compute @workgroup_size(128)
fn main(@builtin(global_invocation_id) index: vec3<u32>) {
  let i = index.x;
  if (i >= params.ray_count) {
    return;
  }

  let ray = rays[i];
  let p = vec3<f32>(ray.px, ray.py, ray.pz);
  let d = vec3<f32>(ray.dx, ray.dy, ray.dz);
  let world = shapes[0u];
  let world_half = vec3<f32>(world.hx, world.hy, world.hz);
  var best = Result(exit_distance(p, d, world_half), 0u, 0u, 0u);

  // The original CPU contract checks daughter containment first.
  // There can be at most one containing daughter in a validated scene.
  for (var index_shape = 1u;
       index_shape < params.shape_count;
       index_shape = index_shape + 1u) {
    let daughter = shapes[index_shape];
    let center = vec3<f32>(daughter.cx, daughter.cy, daughter.cz);
    let half = vec3<f32>(daughter.hx, daughter.hy, daughter.hz);
    let local = p - center;
    if (contains(local, half)) {
      results[i] = Result(
          exit_distance(local, d, half), 2u, daughter.id, 0u);
      return;
    }
  }

  // Select the nearest daughter entry. Strict < preserves the
  // CPU reference's world-first and daughter-order tie policy.
  for (var index_shape = 1u;
       index_shape < params.shape_count;
       index_shape = index_shape + 1u) {
    let daughter = shapes[index_shape];
    let center = vec3<f32>(daughter.cx, daughter.cy, daughter.cz);
    let half = vec3<f32>(daughter.hx, daughter.hy, daughter.hz);
    let distance = entry_distance(p - center, d, half);
    if (distance < best.distance_mm) {
      best = Result(distance, 1u, daughter.id, 0u);
    }
  }
  results[i] = best;
}
)WGSL";

struct DispatchResources {
  WGPUShaderModule shader = nullptr;
  WGPUComputePipeline pipeline = nullptr;
  WGPUBuffer x_buffer = nullptr;
  bool x_buffer_borrowed = false;
  WGPUBuffer geometry_buffer = nullptr;
  bool geometry_buffer_borrowed = false;
  WGPUBuffer y_buffer = nullptr;
  bool y_buffer_borrowed = false;
  WGPUBuffer params_buffer = nullptr;
  WGPUBuffer readback_buffer = nullptr;
  WGPUBindGroupLayout layout = nullptr;
  WGPUBindGroup bind_group = nullptr;
  WGPUCommandEncoder encoder = nullptr;
  WGPUCommandBuffer command_buffer = nullptr;

  ~DispatchResources() {
    if (command_buffer != nullptr) {
      wgpuCommandBufferRelease(command_buffer);
    }
    if (encoder != nullptr) {
      wgpuCommandEncoderRelease(encoder);
    }
    if (bind_group != nullptr) {
      wgpuBindGroupRelease(bind_group);
    }
    if (layout != nullptr) {
      wgpuBindGroupLayoutRelease(layout);
    }
    if (readback_buffer != nullptr) {
      wgpuBufferRelease(readback_buffer);
    }
    if (params_buffer != nullptr) {
      wgpuBufferRelease(params_buffer);
    }
    if (y_buffer != nullptr && !y_buffer_borrowed) {
      wgpuBufferRelease(y_buffer);
    }
    if (x_buffer != nullptr && !x_buffer_borrowed) {
      wgpuBufferRelease(x_buffer);
    }
    if (geometry_buffer != nullptr && !geometry_buffer_borrowed) {
      wgpuBufferRelease(geometry_buffer);
    }
    if (pipeline != nullptr) {
      wgpuComputePipelineRelease(pipeline);
    }
    if (shader != nullptr) {
      wgpuShaderModuleRelease(shader);
    }
  }
};

}  // namespace

class WebGpuBackend::Impl {
 public:
  Impl() {
    try {
      initialize();
    } catch (...) {
      release();
      throw;
    }
  }

  ~Impl() {
    release();
  }

  void initialize() {
    instance = wgpuCreateInstance(nullptr);
    if (instance == nullptr) {
      throw std::runtime_error("wgpuCreateInstance failed");
    }

    AdapterRequestState adapter_state;
    WGPURequestAdapterCallbackInfo adapter_callback =
        WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
    adapter_callback.mode = WGPUCallbackMode_AllowProcessEvents;
    adapter_callback.callback = on_adapter_request;
    adapter_callback.userdata1 = &adapter_state;

    wgpuInstanceRequestAdapter(instance, nullptr, adapter_callback);
    wait_for_callback(instance, adapter_state, "wgpuInstanceRequestAdapter");

    if (adapter_state.adapter == nullptr) {
      throw std::runtime_error(
          "wgpuInstanceRequestAdapter failed: " + adapter_state.error);
    }
    adapter = adapter_state.adapter;

    // Inspect the adapter selected by wgpu-native itself, not just the
    // list of devices that the Vulkan loader could enumerate.
    WGPUAdapterInfo selected = WGPU_ADAPTER_INFO_INIT;
    if (wgpuAdapterGetInfo(adapter, &selected) != WGPUStatus_Success) {
      wgpuAdapterInfoFreeMembers(selected);
      throw std::runtime_error("wgpuAdapterGetInfo failed");
    }
    WebGpuAdapterInfo snapshot;
    snapshot.device = copy_message(selected.device);
    snapshot.description = copy_message(selected.description);
    switch (selected.backendType) {
      case WGPUBackendType_Vulkan: snapshot.backend = "vulkan"; break;
      case WGPUBackendType_Metal: snapshot.backend = "metal"; break;
      case WGPUBackendType_D3D12: snapshot.backend = "d3d12"; break;
      case WGPUBackendType_OpenGL: snapshot.backend = "opengl"; break;
      default: snapshot.backend = "other"; break;
    }
    switch (selected.adapterType) {
      case WGPUAdapterType_CPU: snapshot.adapter_type = "cpu"; break;
      case WGPUAdapterType_DiscreteGPU:
        snapshot.adapter_type = "discrete-gpu"; break;
      case WGPUAdapterType_IntegratedGPU:
        snapshot.adapter_type = "integrated-gpu"; break;
      default: snapshot.adapter_type = "unknown"; break;
    }
    wgpuAdapterInfoFreeMembers(selected);
    selected_adapter = std::move(snapshot);

    DeviceRequestState device_state;
    WGPURequestDeviceCallbackInfo device_callback =
        WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
    device_callback.mode = WGPUCallbackMode_AllowProcessEvents;
    device_callback.callback = on_device_request;
    device_callback.userdata1 = &device_state;

    wgpuAdapterRequestDevice(adapter, nullptr, device_callback);
    wait_for_callback(instance, device_state, "wgpuAdapterRequestDevice");

    if (device_state.device == nullptr) {
      throw std::runtime_error(
          "wgpuAdapterRequestDevice failed: " + device_state.error);
    }
    device = device_state.device;

    queue = wgpuDeviceGetQueue(device);
    if (queue == nullptr) {
      throw std::runtime_error("wgpuDeviceGetQueue failed");
    }

    shader = create_shader_module(device, kAxpyShader);
    if (shader == nullptr) {
      throw std::runtime_error("wgpuDeviceCreateShaderModule failed");
    }

    WGPUComputeState compute = WGPU_COMPUTE_STATE_INIT;
    compute.module = shader;
    compute.entryPoint = string_view("main");

    WGPUComputePipelineDescriptor pipeline_descriptor =
        WGPU_COMPUTE_PIPELINE_DESCRIPTOR_INIT;
    pipeline_descriptor.label = string_view("g4wgpu_axpy_pipeline");
    pipeline_descriptor.compute = compute;

    pipeline =
        wgpuDeviceCreateComputePipeline(device, &pipeline_descriptor);
    if (pipeline == nullptr) {
      throw std::runtime_error("wgpuDeviceCreateComputePipeline failed");
    }
  }

  void release() noexcept {
    // Dispatch resources borrow these persistent buffers, so only the
    // owning backend releases them.
    if (flat_box_ray_buffer != nullptr) {
      wgpuBufferRelease(flat_box_ray_buffer);
      flat_box_ray_buffer = nullptr;
    }
    if (flat_box_result_buffer != nullptr) {
      wgpuBufferRelease(flat_box_result_buffer);
      flat_box_result_buffer = nullptr;
    }
    flat_box_buffer_capacity = 0u;
    // The cached scene buffer belongs to the backend, never to a dispatch.
    if (flat_box_scene_buffer != nullptr) {
      wgpuBufferRelease(flat_box_scene_buffer);
      flat_box_scene_buffer = nullptr;
    }
    flat_box_cached_shapes.clear();
    if (flat_box_fused_pipeline != nullptr) {
      wgpuComputePipelineRelease(flat_box_fused_pipeline);
      flat_box_fused_pipeline = nullptr;
    }
    if (flat_box_fused_shader != nullptr) {
      wgpuShaderModuleRelease(flat_box_fused_shader);
      flat_box_fused_shader = nullptr;
    }
    if (pipeline != nullptr) {
      wgpuComputePipelineRelease(pipeline);
      pipeline = nullptr;
    }
    if (shader != nullptr) {
      wgpuShaderModuleRelease(shader);
      shader = nullptr;
    }
    if (queue != nullptr) {
      wgpuQueueRelease(queue);
      queue = nullptr;
    }
    if (device != nullptr) {
      wgpuDeviceRelease(device);
      device = nullptr;
    }
    if (adapter != nullptr) {
      wgpuAdapterRelease(adapter);
      adapter = nullptr;
    }
    if (instance != nullptr) {
      wgpuInstanceRelease(instance);
      instance = nullptr;
    }
  }

  void axpy(const float a, const std::vector<float>& x,
            std::vector<float>& y) {
    if (x.size() != y.size()) {
      throw std::invalid_argument(
          "WebGpuBackend::axpy requires equal vector lengths");
    }
    if (x.empty()) {
      return;
    }
    if (x.size() > static_cast<std::size_t>(UINT32_MAX)) {
      throw std::overflow_error(
          "WebGpuBackend::axpy input exceeds u32 shader index range");
    }

    const std::uint64_t bytes =
        static_cast<std::uint64_t>(x.size() * sizeof(float));

    DispatchResources resources;
    resources.x_buffer = create_buffer(
        device, "g4wgpu_axpy_x", bytes,
        WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
    resources.y_buffer = create_buffer(
        device, "g4wgpu_axpy_y", bytes,
        WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst |
            WGPUBufferUsage_CopySrc);
    resources.params_buffer = create_buffer(
        device, "g4wgpu_axpy_params", sizeof(AxpyParams),
        WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst);
    resources.readback_buffer = create_buffer(
        device, "g4wgpu_axpy_readback", bytes,
        WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);

    if (resources.x_buffer == nullptr || resources.y_buffer == nullptr ||
        resources.params_buffer == nullptr ||
        resources.readback_buffer == nullptr) {
      throw std::runtime_error("failed to create WebGPU buffers");
    }

    resources.layout =
        wgpuComputePipelineGetBindGroupLayout(pipeline, 0);
    if (resources.layout == nullptr) {
      throw std::runtime_error(
          "wgpuComputePipelineGetBindGroupLayout failed");
    }

    WGPUBindGroupEntry entries[3] = {
        WGPU_BIND_GROUP_ENTRY_INIT,
        WGPU_BIND_GROUP_ENTRY_INIT,
        WGPU_BIND_GROUP_ENTRY_INIT,
    };

    entries[0].binding = 0;
    entries[0].buffer = resources.x_buffer;
    entries[0].size = bytes;

    entries[1].binding = 1;
    entries[1].buffer = resources.y_buffer;
    entries[1].size = bytes;

    entries[2].binding = 2;
    entries[2].buffer = resources.params_buffer;
    entries[2].size = sizeof(AxpyParams);

    WGPUBindGroupDescriptor bind_group_descriptor =
        WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    bind_group_descriptor.label = string_view("g4wgpu_axpy_bind_group");
    bind_group_descriptor.layout = resources.layout;
    bind_group_descriptor.entryCount = 3;
    bind_group_descriptor.entries = entries;

    resources.bind_group =
        wgpuDeviceCreateBindGroup(device, &bind_group_descriptor);
    if (resources.bind_group == nullptr) {
      throw std::runtime_error("wgpuDeviceCreateBindGroup failed");
    }

    WGPUCommandEncoderDescriptor encoder_descriptor =
        WGPU_COMMAND_ENCODER_DESCRIPTOR_INIT;
    encoder_descriptor.label = string_view("g4wgpu_axpy_encoder");
    resources.encoder =
        wgpuDeviceCreateCommandEncoder(device, &encoder_descriptor);
    if (resources.encoder == nullptr) {
      throw std::runtime_error("wgpuDeviceCreateCommandEncoder failed");
    }

    WGPUComputePassDescriptor pass_descriptor =
        WGPU_COMPUTE_PASS_DESCRIPTOR_INIT;
    pass_descriptor.label = string_view("g4wgpu_axpy_pass");
    WGPUComputePassEncoder pass =
        wgpuCommandEncoderBeginComputePass(
            resources.encoder, &pass_descriptor);
    if (pass == nullptr) {
      throw std::runtime_error(
          "wgpuCommandEncoderBeginComputePass failed");
    }

    wgpuComputePassEncoderSetPipeline(pass, pipeline);
    wgpuComputePassEncoderSetBindGroup(
        pass, 0, resources.bind_group, 0, nullptr);

    const std::uint32_t workgroups =
        (static_cast<std::uint32_t>(x.size()) + 255u) / 256u;
    wgpuComputePassEncoderDispatchWorkgroups(pass, workgroups, 1, 1);
    wgpuComputePassEncoderEnd(pass);
    wgpuComputePassEncoderRelease(pass);

    wgpuCommandEncoderCopyBufferToBuffer(
        resources.encoder, resources.y_buffer, 0,
        resources.readback_buffer, 0, bytes);

    WGPUCommandBufferDescriptor command_buffer_descriptor =
        WGPU_COMMAND_BUFFER_DESCRIPTOR_INIT;
    command_buffer_descriptor.label =
        string_view("g4wgpu_axpy_command_buffer");
    resources.command_buffer =
        wgpuCommandEncoderFinish(
            resources.encoder, &command_buffer_descriptor);
    if (resources.command_buffer == nullptr) {
      throw std::runtime_error("wgpuCommandEncoderFinish failed");
    }

    const AxpyParams params{
        a, static_cast<std::uint32_t>(x.size()), 0u, 0u};

    wgpuQueueWriteBuffer(
        queue, resources.x_buffer, 0, x.data(), bytes);
    wgpuQueueWriteBuffer(
        queue, resources.y_buffer, 0, y.data(), bytes);
    wgpuQueueWriteBuffer(
        queue, resources.params_buffer, 0, &params, sizeof(params));
    wgpuQueueSubmit(queue, 1, &resources.command_buffer);

    BufferMapState map_state;
    WGPUBufferMapCallbackInfo map_callback =
        WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    map_callback.mode = WGPUCallbackMode_AllowProcessEvents;
    map_callback.callback = on_buffer_map;
    map_callback.userdata1 = &map_state;

    wgpuBufferMapAsync(
        resources.readback_buffer, WGPUMapMode_Read, 0, bytes,
        map_callback);
    wgpuDevicePoll(device, WGPU_TRUE, nullptr);
    wait_for_callback(instance, map_state, "wgpuBufferMapAsync");

    if (!map_state.success) {
      throw std::runtime_error(
          "WebGPU buffer mapping failed: " + map_state.error);
    }

    const void* mapped =
        wgpuBufferGetConstMappedRange(
            resources.readback_buffer, 0, bytes);
    if (mapped == nullptr) {
      wgpuBufferUnmap(resources.readback_buffer);
      throw std::runtime_error(
          "wgpuBufferGetConstMappedRange returned null");
    }

    std::memcpy(
        y.data(), mapped, static_cast<std::size_t>(bytes));
    wgpuBufferUnmap(resources.readback_buffer);
  }


  std::vector<double> box_distance_batch(
      const AxisAlignedBox& box,
      const std::vector<BoxRay>& rays,
      const char* entry_point, const bool require_inside) {
    const auto finite_f32 = [](double value) -> float {
      if (!std::isfinite(value) ||
          std::fabs(value) >
              static_cast<double>(std::numeric_limits<float>::max())) {
        throw std::invalid_argument(
            "Box GPU input must be representable by finite f32");
      }
      const float converted = static_cast<float>(value);
      if (!std::isfinite(converted)) {
        throw std::invalid_argument(
            "Box GPU float conversion failed");
      }
      return converted;
    };

    const GpuBoxParams parameters{
        finite_f32(box.half_lengths_mm.x),
        finite_f32(box.half_lengths_mm.y),
        finite_f32(box.half_lengths_mm.z),
        static_cast<std::uint32_t>(rays.size())};
    if (!(parameters.half_x > 0.0f) ||
        !(parameters.half_y > 0.0f) ||
        !(parameters.half_z > 0.0f)) {
      throw std::invalid_argument(
          "Box GPU half lengths must be positive in f32");
    }
    constexpr std::size_t kMaxRays = 65535u * 128u;
    if (rays.size() > kMaxRays) {
      throw std::overflow_error(
          "Box GPU batch exceeds portable workgroup dispatch limit");
    }
    if (rays.empty()) {
      return {};
    }

    std::vector<GpuBoxRay> inputs;
    inputs.reserve(rays.size());
    for (const BoxRay& ray : rays) {
      // A Geant4 navigation-like DistanceToOut is only defined for
      // origins inside/on this solid. Validate original f64 inputs before
      // any f32 narrowing (the CPU function also checks the direction).
      if (require_inside) {
        (void)box_distance_to_out_mm(
            box, ray.position_mm, ray.direction);
      }
      const float px = finite_f32(ray.position_mm.x);
      const float py = finite_f32(ray.position_mm.y);
      const float pz = finite_f32(ray.position_mm.z);
      const double direction_norm =
          std::hypot(
              ray.direction.x, ray.direction.y, ray.direction.z);
      if (!(direction_norm > 0.0) ||
          !std::isfinite(direction_norm)) {
        throw std::invalid_argument(
            "Box GPU direction must be finite and nonzero");
      }
      const float dx =
          finite_f32(ray.direction.x / direction_norm);
      const float dy =
          finite_f32(ray.direction.y / direction_norm);
      const float dz =
          finite_f32(ray.direction.z / direction_norm);
      inputs.push_back(GpuBoxRay{
          px, py, pz, 0.0f,
          dx, dy, dz, 0.0f});
    }

    const std::uint64_t input_bytes =
        static_cast<std::uint64_t>(
            inputs.size() * sizeof(GpuBoxRay));
    const std::uint64_t output_bytes =
        static_cast<std::uint64_t>(
            inputs.size() * sizeof(float));

    DispatchResources resources;
    resources.shader = create_shader_module(
        device, kBoxEntryShader, "g4wgpu_box_entry_shader");
    if (resources.shader == nullptr) {
      throw std::runtime_error(
          "failed to create Box entry shader module");
    }

    WGPUComputeState compute = WGPU_COMPUTE_STATE_INIT;
    compute.module = resources.shader;
    compute.entryPoint = string_view(entry_point);
    WGPUComputePipelineDescriptor pipeline_descriptor =
        WGPU_COMPUTE_PIPELINE_DESCRIPTOR_INIT;
    pipeline_descriptor.label =
        string_view("g4wgpu_box_entry_pipeline");
    pipeline_descriptor.compute = compute;
    resources.pipeline =
        wgpuDeviceCreateComputePipeline(
            device, &pipeline_descriptor);
    if (resources.pipeline == nullptr) {
      throw std::runtime_error(
          "failed to create Box entry compute pipeline");
    }

    resources.x_buffer = create_buffer(
        device, "g4wgpu_box_rays", input_bytes,
        WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
    resources.y_buffer = create_buffer(
        device, "g4wgpu_box_distances", output_bytes,
        WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc);
    resources.params_buffer = create_buffer(
        device, "g4wgpu_box_params", sizeof(GpuBoxParams),
        WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst);
    resources.readback_buffer = create_buffer(
        device, "g4wgpu_box_readback", output_bytes,
        WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    if (resources.x_buffer == nullptr ||
        resources.y_buffer == nullptr ||
        resources.params_buffer == nullptr ||
        resources.readback_buffer == nullptr) {
      throw std::runtime_error(
          "failed to create Box entry buffers");
    }

    resources.layout = wgpuComputePipelineGetBindGroupLayout(
        resources.pipeline, 0);
    if (resources.layout == nullptr) {
      throw std::runtime_error(
          "failed to get Box entry bind group layout");
    }

    WGPUBindGroupEntry entries[3] = {
        WGPU_BIND_GROUP_ENTRY_INIT,
        WGPU_BIND_GROUP_ENTRY_INIT,
        WGPU_BIND_GROUP_ENTRY_INIT};
    entries[0].binding = 0;
    entries[0].buffer = resources.x_buffer;
    entries[0].size = input_bytes;
    entries[1].binding = 1;
    entries[1].buffer = resources.y_buffer;
    entries[1].size = output_bytes;
    entries[2].binding = 2;
    entries[2].buffer = resources.params_buffer;
    entries[2].size = sizeof(GpuBoxParams);

    WGPUBindGroupDescriptor bind_group_descriptor =
        WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    bind_group_descriptor.label =
        string_view("g4wgpu_box_entry_bind_group");
    bind_group_descriptor.layout = resources.layout;
    bind_group_descriptor.entryCount = 3;
    bind_group_descriptor.entries = entries;
    resources.bind_group =
        wgpuDeviceCreateBindGroup(
            device, &bind_group_descriptor);
    if (resources.bind_group == nullptr) {
      throw std::runtime_error(
          "failed to create Box entry bind group");
    }

    wgpuQueueWriteBuffer(
        queue, resources.x_buffer, 0,
        inputs.data(), input_bytes);
    wgpuQueueWriteBuffer(
        queue, resources.params_buffer, 0,
        &parameters, sizeof(parameters));

    WGPUCommandEncoderDescriptor encoder_descriptor =
        WGPU_COMMAND_ENCODER_DESCRIPTOR_INIT;
    encoder_descriptor.label =
        string_view("g4wgpu_box_entry_encoder");
    resources.encoder =
        wgpuDeviceCreateCommandEncoder(
            device, &encoder_descriptor);
    if (resources.encoder == nullptr) {
      throw std::runtime_error(
          "failed to create Box entry command encoder");
    }
    WGPUComputePassDescriptor pass_descriptor =
        WGPU_COMPUTE_PASS_DESCRIPTOR_INIT;
    pass_descriptor.label =
        string_view("g4wgpu_box_entry_pass");
    WGPUComputePassEncoder pass =
        wgpuCommandEncoderBeginComputePass(
            resources.encoder, &pass_descriptor);
    if (pass == nullptr) {
      throw std::runtime_error(
          "failed to start Box entry pass");
    }

    wgpuComputePassEncoderSetPipeline(
        pass, resources.pipeline);
    wgpuComputePassEncoderSetBindGroup(
        pass, 0, resources.bind_group, 0, nullptr);
    const std::uint32_t workgroups =
        static_cast<std::uint32_t>(
            (rays.size() + 127u) / 128u);
    wgpuComputePassEncoderDispatchWorkgroups(
        pass, workgroups, 1u, 1u);
    wgpuComputePassEncoderEnd(pass);
    wgpuComputePassEncoderRelease(pass);

    wgpuCommandEncoderCopyBufferToBuffer(
        resources.encoder, resources.y_buffer, 0,
        resources.readback_buffer, 0, output_bytes);

    WGPUCommandBufferDescriptor command_descriptor =
        WGPU_COMMAND_BUFFER_DESCRIPTOR_INIT;
    command_descriptor.label =
        string_view("g4wgpu_box_entry_command");
    resources.command_buffer =
        wgpuCommandEncoderFinish(
            resources.encoder, &command_descriptor);
    if (resources.command_buffer == nullptr) {
      throw std::runtime_error(
          "failed to finish Box entry command buffer");
    }
    wgpuQueueSubmit(queue, 1, &resources.command_buffer);

    BufferMapState map_state;
    WGPUBufferMapCallbackInfo callback =
        WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    callback.mode = WGPUCallbackMode_AllowProcessEvents;
    callback.callback = on_buffer_map;
    callback.userdata1 = &map_state;
    wgpuBufferMapAsync(
        resources.readback_buffer, WGPUMapMode_Read,
        0, output_bytes, callback);
    wgpuDevicePoll(device, WGPU_TRUE, nullptr);
    wait_for_callback(
        instance, map_state, "Box entry readback");

    if (!map_state.success) {
      throw std::runtime_error(
          "Box entry readback failed: " + map_state.error);
    }
    const void* mapped = wgpuBufferGetConstMappedRange(
        resources.readback_buffer, 0, output_bytes);
    if (mapped == nullptr) {
      wgpuBufferUnmap(resources.readback_buffer);
      throw std::runtime_error(
          "Box entry mapped range is null");
    }

    std::vector<float> output(rays.size());
    std::memcpy(
        output.data(), mapped,
        static_cast<std::size_t>(output_bytes));
    wgpuBufferUnmap(resources.readback_buffer);

    std::vector<double> distances;
    distances.reserve(output.size());
    for (const float value : output) {
      if (std::isnan(value) || value < 0.0f) {
        throw std::runtime_error(
            "Box GPU kernel returned invalid distance");
      }
      distances.push_back(static_cast<double>(value));
    }
    return distances;
  }


  std::vector<FlatBoundary> flat_box_fused_candidates_batch(
      const FlatBoxScene& scene,
      const std::vector<BoxRay>& rays,
      FlatBoxStageTimings* timings) {
    // Host timings, not GPU timestamp queries. Individual stages
    // intentionally exclude unrelated allocations/setup where possible.
    const auto now = [] { return std::chrono::steady_clock::now(); };
    const auto ms = [&](const auto start) {
      return std::chrono::duration<double, std::milli>(now() - start).count();
    };
    auto began = now();
    constexpr std::size_t kMaxRays = 8192u;
    constexpr std::size_t kMaxDaughters = 64u;
    if (rays.size() > kMaxRays ||
        scene.daughters.size() > kMaxDaughters) {
      throw std::overflow_error(
          "fused flat Box batch exceeds bounded prototype limits");
    }

    // The public experimental API still validates all original f64
    // geometry/rays; the Geant4 navigator remains authoritative.
    if (rays.empty()) {
      (void)flat_box_next_boundary_mm(
          scene, BoxVector3{}, BoxVector3{1.0, 0.0, 0.0});
      return {};
    }
    for (const auto& ray : rays) {
      (void)flat_box_next_boundary_mm(
          scene, ray.position_mm, ray.direction);
    }
    if (timings != nullptr) timings->backend_preflight_ms = ms(began);
    began = now();

    const auto narrow = [](const double x) -> float {
      if (!std::isfinite(x) ||
          std::fabs(x) >
              static_cast<double>(std::numeric_limits<float>::max())) {
        throw std::invalid_argument(
            "flat Box GPU input is not finite f32");
      }
      const float y = static_cast<float>(x);
      if (!std::isfinite(y)) {
        throw std::invalid_argument("flat Box f32 conversion failed");
      }
      return y;
    };

    std::vector<GpuFlatBox> shapes;
    shapes.reserve(scene.daughters.size() + 1u);
    const auto world = scene.world.half_lengths_mm;
    shapes.push_back(GpuFlatBox{
        0.0f, 0.0f, 0.0f, 0u,
        narrow(world.x), narrow(world.y), narrow(world.z), 0.0f});
    for (const auto& item : scene.daughters) {
      const auto c = item.center_mm;
      const auto h = item.box.half_lengths_mm;
      shapes.push_back(GpuFlatBox{
          narrow(c.x), narrow(c.y), narrow(c.z), item.id,
          narrow(h.x), narrow(h.y), narrow(h.z), 0.0f});
    }
    for (const auto& shape : shapes) {
      if (!(shape.hx > 0.0f) || !(shape.hy > 0.0f) ||
          !(shape.hz > 0.0f)) {
        throw std::invalid_argument(
            "flat Box shape dimensions underflow f32");
      }
    }

    std::vector<GpuBoxRay> staged;
    staged.reserve(rays.size());
    for (const auto& ray : rays) {
      const auto p = ray.position_mm;
      const auto d = ray.direction;
      const double norm = std::hypot(d.x, d.y, d.z);
      if (!(norm > 0.0) || !std::isfinite(norm)) {
        throw std::invalid_argument(
            "flat Box GPU direction must be finite and nonzero");
      }
      staged.push_back(GpuBoxRay{
          narrow(p.x), narrow(p.y), narrow(p.z), 0.0f,
          narrow(d.x / norm), narrow(d.y / norm),
          narrow(d.z / norm), 0.0f});
    }

    const GpuFlatParams params{
        static_cast<std::uint32_t>(rays.size()),
        static_cast<std::uint32_t>(shapes.size()), 0u, 0u};
    const std::uint64_t ray_bytes =
        staged.size() * sizeof(GpuBoxRay);
    const std::uint64_t shape_bytes =
        shapes.size() * sizeof(GpuFlatBox);
    const std::uint64_t output_bytes =
        rays.size() * sizeof(GpuFlatResult);
    if (timings != nullptr) timings->staging_ms = ms(began);
    began = now();

    // Compile once per backend instance. The compiled module/pipeline
    // outlive per-dispatch staging buffers and are released before the
    // owning WebGPU device during Impl::release().
    if (flat_box_fused_pipeline == nullptr) {
      WGPUShaderModule new_shader = create_shader_module(
          device, kFlatBoxFusedShader, "g4wgpu_flat_box_fused_shader");
      if (new_shader == nullptr) {
        throw std::runtime_error("failed to create flat Box shader");
      }
      WGPUComputeState compute = WGPU_COMPUTE_STATE_INIT;
      compute.module = new_shader;
      compute.entryPoint = string_view("main");
      WGPUComputePipelineDescriptor pipeline_descriptor =
          WGPU_COMPUTE_PIPELINE_DESCRIPTOR_INIT;
      pipeline_descriptor.label =
          string_view("g4wgpu_flat_box_fused_pipeline");
      pipeline_descriptor.compute = compute;
      WGPUComputePipeline new_pipeline =
          wgpuDeviceCreateComputePipeline(
              device, &pipeline_descriptor);
      if (new_pipeline == nullptr) {
        wgpuShaderModuleRelease(new_shader);
        throw std::runtime_error(
            "failed to create flat Box compute pipeline");
      }
      flat_box_fused_shader = new_shader;
      flat_box_fused_pipeline = new_pipeline;
      ++flat_box_fused_pipeline_creations;
    }
    if (timings != nullptr) timings->pipeline_ms = ms(began);
    began = now();

    DispatchResources resources;
    // Capacity grows only when necessary. Buffers belong to this backend;
    // the per-dispatch bind group uses the active byte length, not capacity.
    // Creating both replacements before exchanging handles preserves a
    // usable old cache if allocation fails halfway through.
    if (rays.size() > flat_box_buffer_capacity) {
      WGPUBuffer new_rays = create_buffer(
          device, "g4wgpu_flat_box_rays", ray_bytes,
          WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
      if (new_rays == nullptr) {
        throw std::runtime_error("failed to allocate fused Box ray buffer");
      }
      WGPUBuffer new_results = create_buffer(
          device, "g4wgpu_flat_box_results", output_bytes,
          WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc);
      if (new_results == nullptr) {
        wgpuBufferRelease(new_rays);
        throw std::runtime_error("failed to allocate fused Box result buffer");
      }
      if (flat_box_ray_buffer != nullptr) {
        wgpuBufferRelease(flat_box_ray_buffer);
      }
      if (flat_box_result_buffer != nullptr) {
        wgpuBufferRelease(flat_box_result_buffer);
      }
      flat_box_ray_buffer = new_rays;
      flat_box_result_buffer = new_results;
      flat_box_buffer_capacity = rays.size();
      ++flat_box_buffer_growths;
    }
    resources.x_buffer = flat_box_ray_buffer;
    resources.x_buffer_borrowed = true;
    // Cache only the immutable shape descriptor buffer on this backend.
    // Ray/result buffers remain per-call until the next roadmap milestone.
    // Comparing actual staged descriptors avoids relying on caller identity
    // or a hash with collisions. f64 inputs have already been validated.
    const bool shape_buffer_changed =
        flat_box_scene_buffer == nullptr ||
        flat_box_cached_shapes.size() != shapes.size() ||
        std::memcmp(flat_box_cached_shapes.data(), shapes.data(),
                    static_cast<std::size_t>(shape_bytes)) != 0;
    if (flat_box_scene_buffer == nullptr ||
        flat_box_cached_shapes.size() != shapes.size()) {
      WGPUBuffer new_buffer = create_buffer(
          device, "g4wgpu_flat_box_shapes", shape_bytes,
          WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
      if (new_buffer == nullptr) {
        throw std::runtime_error("failed to allocate flat Box scene buffer");
      }
      // No dispatch can still be using the previous scene buffer: this
      // experimental backend completes readback before each call returns.
      if (flat_box_scene_buffer != nullptr) {
        wgpuBufferRelease(flat_box_scene_buffer);
      }
      flat_box_scene_buffer = new_buffer;
      flat_box_cached_shapes.clear();
      ++flat_box_scene_buffer_creations;
    }
    resources.geometry_buffer = flat_box_scene_buffer;
    resources.geometry_buffer_borrowed = true;
    resources.y_buffer = flat_box_result_buffer;
    resources.y_buffer_borrowed = true;
    resources.params_buffer = create_buffer(
        device, "g4wgpu_flat_box_params", sizeof(params),
        WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst);
    resources.readback_buffer = create_buffer(
        device, "g4wgpu_flat_box_readback", output_bytes,
        WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    if (resources.x_buffer == nullptr ||
        resources.geometry_buffer == nullptr ||
        resources.y_buffer == nullptr ||
        resources.params_buffer == nullptr ||
        resources.readback_buffer == nullptr) {
      throw std::runtime_error("failed to allocate flat Box GPU buffers");
    }

    resources.layout = wgpuComputePipelineGetBindGroupLayout(
        flat_box_fused_pipeline, 0);
    if (resources.layout == nullptr) {
      throw std::runtime_error("flat Box bind group layout unavailable");
    }
    WGPUBindGroupEntry entries[4] = {
        WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT,
        WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT};
    entries[0].binding = 0u;
    entries[0].buffer = resources.x_buffer;
    entries[0].size = ray_bytes;
    entries[1].binding = 1u;
    entries[1].buffer = resources.geometry_buffer;
    entries[1].size = shape_bytes;
    entries[2].binding = 2u;
    entries[2].buffer = resources.y_buffer;
    entries[2].size = output_bytes;
    entries[3].binding = 3u;
    entries[3].buffer = resources.params_buffer;
    entries[3].size = sizeof(params);

    WGPUBindGroupDescriptor bind_desc = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    bind_desc.label = string_view("g4wgpu_flat_box_bind_group");
    bind_desc.layout = resources.layout;
    bind_desc.entryCount = 4u;
    bind_desc.entries = entries;
    resources.bind_group = wgpuDeviceCreateBindGroup(device, &bind_desc);
    if (resources.bind_group == nullptr) {
      throw std::runtime_error("flat Box bind group creation failed");
    }
    if (timings != nullptr) timings->resources_ms = ms(began);
    began = now();

    wgpuQueueWriteBuffer(
        queue, resources.x_buffer, 0, staged.data(), ray_bytes);
    if (shape_buffer_changed) {
      wgpuQueueWriteBuffer(
          queue, resources.geometry_buffer, 0, shapes.data(), shape_bytes);
      flat_box_cached_shapes = shapes;
      ++flat_box_scene_uploads;
    }
    wgpuQueueWriteBuffer(
        queue, resources.params_buffer, 0, &params, sizeof(params));
    if (timings != nullptr) timings->upload_ms = ms(began);
    began = now();

    WGPUCommandEncoderDescriptor encoder_desc =
        WGPU_COMMAND_ENCODER_DESCRIPTOR_INIT;
    encoder_desc.label = string_view("g4wgpu_flat_box_encoder");
    resources.encoder = wgpuDeviceCreateCommandEncoder(
        device, &encoder_desc);
    if (resources.encoder == nullptr) {
      throw std::runtime_error("flat Box encoder creation failed");
    }
    WGPUComputePassDescriptor pass_desc =
        WGPU_COMPUTE_PASS_DESCRIPTOR_INIT;
    pass_desc.label = string_view("g4wgpu_flat_box_pass");
    WGPUComputePassEncoder pass = wgpuCommandEncoderBeginComputePass(
        resources.encoder, &pass_desc);
    if (pass == nullptr) {
      throw std::runtime_error("flat Box compute pass creation failed");
    }
    wgpuComputePassEncoderSetPipeline(pass, flat_box_fused_pipeline);
    wgpuComputePassEncoderSetBindGroup(
        pass, 0u, resources.bind_group, 0u, nullptr);
    const std::uint32_t workgroups =
        static_cast<std::uint32_t>((rays.size() + 127u) / 128u);
    wgpuComputePassEncoderDispatchWorkgroups(
        pass, workgroups, 1u, 1u);
    wgpuComputePassEncoderEnd(pass);
    wgpuComputePassEncoderRelease(pass);

    wgpuCommandEncoderCopyBufferToBuffer(
        resources.encoder, resources.y_buffer, 0u,
        resources.readback_buffer, 0u, output_bytes);
    WGPUCommandBufferDescriptor command_desc =
        WGPU_COMMAND_BUFFER_DESCRIPTOR_INIT;
    command_desc.label = string_view("g4wgpu_flat_box_command");
    resources.command_buffer = wgpuCommandEncoderFinish(
        resources.encoder, &command_desc);
    if (resources.command_buffer == nullptr) {
      throw std::runtime_error("flat Box command creation failed");
    }
    wgpuQueueSubmit(queue, 1u, &resources.command_buffer);
    if (timings != nullptr) timings->submit_ms = ms(began);
    began = now();

    BufferMapState map_state;
    WGPUBufferMapCallbackInfo callback =
        WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    callback.mode = WGPUCallbackMode_AllowProcessEvents;
    callback.callback = on_buffer_map;
    callback.userdata1 = &map_state;
    wgpuBufferMapAsync(
        resources.readback_buffer, WGPUMapMode_Read,
        0u, output_bytes, callback);
    wgpuDevicePoll(device, WGPU_TRUE, nullptr);
    wait_for_callback(instance, map_state, "flat Box readback");
    if (!map_state.success) {
      throw std::runtime_error(
          "flat Box readback failed: " + map_state.error);
    }
    const void* mapped = wgpuBufferGetConstMappedRange(
        resources.readback_buffer, 0u, output_bytes);
    if (mapped == nullptr) {
      wgpuBufferUnmap(resources.readback_buffer);
      throw std::runtime_error("flat Box mapped range unavailable");
    }
    std::vector<GpuFlatResult> output(rays.size());
    std::memcpy(output.data(), mapped,
                static_cast<std::size_t>(output_bytes));
    wgpuBufferUnmap(resources.readback_buffer);
    if (timings != nullptr) timings->readback_ms = ms(began);
    began = now();

    std::vector<FlatBoundary> candidates;
    candidates.reserve(output.size());
    for (const auto& item : output) {
      if (item.kind > 2u) {
        throw std::runtime_error(
            "flat Box shader returned invalid boundary kind");
      }
      candidates.push_back(FlatBoundary{
          static_cast<FlatBoundaryKind>(item.kind),
          static_cast<double>(item.distance_mm),
          item.daughter_id});
    }
    if (timings != nullptr) timings->decode_ms = ms(began);
    return candidates;
  }

  WebGpuAdapterInfo selected_adapter;
  WGPUInstance instance = nullptr;
  WGPUAdapter adapter = nullptr;
  WGPUDevice device = nullptr;
  WGPUQueue queue = nullptr;
  WGPUShaderModule shader = nullptr;
  WGPUComputePipeline pipeline = nullptr;

  // Lifetime: one module/pipeline per WebGpuBackend instance. The
  // benchmark and GPU integration test verify successful reuse.
  WGPUShaderModule flat_box_fused_shader = nullptr;
  WGPUComputePipeline flat_box_fused_pipeline = nullptr;
  std::size_t flat_box_fused_pipeline_creations = 0u;
  WGPUBuffer flat_box_scene_buffer = nullptr;
  std::vector<GpuFlatBox> flat_box_cached_shapes;
  std::size_t flat_box_scene_buffer_creations = 0u;
  std::size_t flat_box_scene_uploads = 0u;
  WGPUBuffer flat_box_ray_buffer = nullptr;
  WGPUBuffer flat_box_result_buffer = nullptr;
  std::size_t flat_box_buffer_capacity = 0u;
  std::size_t flat_box_buffer_growths = 0u;
};

WebGpuBackend::WebGpuBackend() : impl_(std::make_unique<Impl>()) {}

WebGpuBackend::~WebGpuBackend() = default;

WebGpuBackend::WebGpuBackend(WebGpuBackend&&) noexcept = default;

WebGpuBackend& WebGpuBackend::operator=(WebGpuBackend&&) noexcept = default;

std::string_view WebGpuBackend::name() const noexcept {
  return "webgpu/wgpu-native";
}

const WebGpuAdapterInfo& WebGpuBackend::adapter_info() const noexcept {
  return impl_->selected_adapter;
}

void WebGpuBackend::axpy(const double a, const std::vector<double>& x,
                         std::vector<double>& y) {
  if (x.size() != y.size()) {
    throw std::invalid_argument(
        "WebGpuBackend::axpy requires equal vector lengths");
  }

  std::vector<float> x_staging(x.size());
  std::vector<float> y_staging(y.size());

  std::transform(
      x.begin(), x.end(), x_staging.begin(),
      [](double value) { return static_cast<float>(value); });
  std::transform(
      y.begin(), y.end(), y_staging.begin(),
      [](double value) { return static_cast<float>(value); });

  impl_->axpy(static_cast<float>(a), x_staging, y_staging);

  std::transform(
      y_staging.begin(), y_staging.end(), y.begin(),
      [](float value) { return static_cast<double>(value); });
}

std::vector<FlatBoundary> WebGpuBackend::flat_box_fused_candidates_batch(
    const FlatBoxScene& scene,
    const std::vector<BoxRay>& rays,
    FlatBoxStageTimings* timings) {
  return impl_->flat_box_fused_candidates_batch(scene, rays, timings);
}

std::size_t WebGpuBackend::flat_box_fused_pipeline_creations()
    const noexcept {
  return impl_->flat_box_fused_pipeline_creations;
}

FlatBoxSceneBufferStats WebGpuBackend::flat_box_scene_buffer_stats()
    const noexcept {
  return {impl_->flat_box_scene_buffer_creations,
          impl_->flat_box_scene_uploads};
}

FlatBoxRayResultBufferStats WebGpuBackend::flat_box_ray_result_buffer_stats()
    const noexcept {
  return {impl_->flat_box_buffer_capacity, impl_->flat_box_buffer_growths};
}

std::vector<double> WebGpuBackend::box_distance_to_in_batch(
    const AxisAlignedBox& box,
    const std::vector<BoxRay>& rays) {
  return impl_->box_distance_batch(box, rays, "main", false);
}

std::vector<double> WebGpuBackend::box_distance_to_out_batch(
    const AxisAlignedBox& box,
    const std::vector<BoxRay>& rays) {
  return impl_->box_distance_batch(box, rays, "exit_main", true);
}

namespace {

// The safety shaders consume only ray positions, not directions. Reuse
// the existing 32-byte BoxRay staging layout to avoid a second GPU format.
// The fixed direction is never used by a safety shader.
std::vector<BoxRay> box_safety_positions_as_rays(
    const std::vector<BoxVector3>& positions) {
  std::vector<BoxRay> rays;
  rays.reserve(positions.size());
  for (const BoxVector3& position : positions) {
    rays.push_back(BoxRay{position, BoxVector3{1.0, 0.0, 0.0}});
  }
  return rays;
}

}  // namespace

std::vector<double> WebGpuBackend::box_safety_to_in_batch(
    const AxisAlignedBox& box,
    const std::vector<BoxVector3>& positions) {
  return impl_->box_distance_batch(
      box, box_safety_positions_as_rays(positions),
      "safety_in_main", false);
}

std::vector<double> WebGpuBackend::box_safety_to_out_batch(
    const AxisAlignedBox& box,
    const std::vector<BoxVector3>& positions) {
  return impl_->box_distance_batch(
      box, box_safety_positions_as_rays(positions),
      "safety_out_main", false);
}

namespace {

std::vector<BoxVector3> orb_positions_as_box_positions(
    const std::vector<OrbVector3>& positions) {
  std::vector<BoxVector3> result;
  result.reserve(positions.size());
  for (const OrbVector3& position : positions) {
    result.push_back(BoxVector3{position.x, position.y, position.z});
  }
  return result;
}

}  // namespace

std::vector<double> WebGpuBackend::tubs_safety_to_in_batch(
    const PortableSolidTubs& tubs,
    const std::vector<TubsVector3>& positions) {
  (void)tubs_safety_to_in_mm(tubs, TubsVector3{});
  const AxisAlignedBox staging_box{{
      tubs.outer_radius_mm, tubs.outer_radius_mm, tubs.half_length_z_mm}};
  std::vector<BoxVector3> staged;
  staged.reserve(positions.size());
  for (const auto& p : positions) {
    staged.push_back({p.x, p.y, p.z});
  }
  return impl_->box_distance_batch(
      staging_box, box_safety_positions_as_rays(staged),
      "tubs_safety_in_main", false);
}

std::vector<double> WebGpuBackend::tubs_safety_to_out_batch(
    const PortableSolidTubs& tubs,
    const std::vector<TubsVector3>& positions) {
  (void)tubs_safety_to_out_mm(tubs, TubsVector3{});
  const AxisAlignedBox staging_box{{
      tubs.outer_radius_mm, tubs.outer_radius_mm, tubs.half_length_z_mm}};
  std::vector<BoxVector3> staged;
  staged.reserve(positions.size());
  for (const auto& p : positions) {
    staged.push_back({p.x, p.y, p.z});
  }
  return impl_->box_distance_batch(
      staging_box, box_safety_positions_as_rays(staged),
      "tubs_safety_out_main", false);
}

std::vector<double> WebGpuBackend::orb_safety_to_in_batch(
    const PortableOrb& orb, const std::vector<OrbVector3>& positions) {
  (void)orb_safety_to_in_mm(orb, OrbVector3{});
  const AxisAlignedBox staging_box{{orb.radius_mm, orb.radius_mm,
                                    orb.radius_mm}};
  return impl_->box_distance_batch(
      staging_box,
      box_safety_positions_as_rays(
          orb_positions_as_box_positions(positions)),
      "orb_safety_in_main", false);
}

std::vector<double> WebGpuBackend::orb_safety_to_out_batch(
    const PortableOrb& orb, const std::vector<OrbVector3>& positions) {
  (void)orb_safety_to_out_mm(orb, OrbVector3{});
  const AxisAlignedBox staging_box{{orb.radius_mm, orb.radius_mm,
                                    orb.radius_mm}};
  return impl_->box_distance_batch(
      staging_box,
      box_safety_positions_as_rays(
          orb_positions_as_box_positions(positions)),
      "orb_safety_out_main", false);
}


std::vector<double> WebGpuBackend::tubs_distance_to_in_batch(
    const PortableSolidTubs& tubs, const std::vector<TubsRay>& rays) {
  // Validate f64 geometry before GPU staging narrows it to f32.
  (void)tubs_safety_to_in_mm(tubs, TubsVector3{});
  const AxisAlignedBox staging_box{{
      tubs.outer_radius_mm, tubs.outer_radius_mm, tubs.half_length_z_mm}};
  std::vector<BoxRay> staged;
  staged.reserve(rays.size());
  for (const TubsRay& ray : rays) {
    staged.push_back(BoxRay{
        {ray.position_mm.x, ray.position_mm.y, ray.position_mm.z},
        {ray.direction.x, ray.direction.y, ray.direction.z}});
  }
  return impl_->box_distance_batch(
      staging_box, staged, "tubs_entry_main", false);
}

std::vector<double> WebGpuBackend::tubs_distance_to_out_batch(
    const PortableSolidTubs& tubs, const std::vector<TubsRay>& rays) {
  // The enclosing Box is NOT a valid substitute for a radial Tubs
  // containment test. Check every original f64 origin/direction using
  // the portable CPU reference before narrowing inputs for the GPU.
  (void)tubs_safety_to_out_mm(tubs, TubsVector3{});
  const AxisAlignedBox staging_box{{
      tubs.outer_radius_mm, tubs.outer_radius_mm, tubs.half_length_z_mm}};
  std::vector<BoxRay> staged;
  staged.reserve(rays.size());
  for (const TubsRay& ray : rays) {
    (void)tubs_distance_to_out_mm(tubs, ray.position_mm, ray.direction);
    staged.push_back(BoxRay{
        {ray.position_mm.x, ray.position_mm.y, ray.position_mm.z},
        {ray.direction.x, ray.direction.y, ray.direction.z}});
  }
  // Containment was validated against Tubs. Do not request Box-only
  // containment checking in the shared f32 staging/dispatch helper.
  return impl_->box_distance_batch(
      staging_box, staged, "tubs_exit_main", false);
}

std::vector<double> WebGpuBackend::orb_distance_to_in_batch(
    const PortableOrb& orb, const std::vector<OrbRay>& rays) {
  // Validate the original f64 radius before any f32 narrowing. GPU
  // staging performs its own range and normalized-direction checks.
  (void)orb_safety_to_in_mm(orb, OrbVector3{});
  const AxisAlignedBox staging_box{{orb.radius_mm, orb.radius_mm,
                                    orb.radius_mm}};
  std::vector<BoxRay> staged;
  staged.reserve(rays.size());
  for (const OrbRay& ray : rays) {
    staged.push_back(BoxRay{
        BoxVector3{ray.position_mm.x,
                   ray.position_mm.y,
                   ray.position_mm.z},
        BoxVector3{ray.direction.x,
                   ray.direction.y,
                   ray.direction.z}});
  }
  return impl_->box_distance_batch(
      staging_box, staged, "orb_entry_main", false);
}

std::vector<double> WebGpuBackend::orb_distance_to_out_batch(
    const PortableOrb& orb, const std::vector<OrbRay>& rays) {
  // Validate true Orb containment in f64: a point inside the bounding
  // Box can be outside the sphere, and would produce a false exit.
  (void)orb_safety_to_out_mm(orb, OrbVector3{});
  const AxisAlignedBox staging_box{{orb.radius_mm, orb.radius_mm,
                                    orb.radius_mm}};
  std::vector<BoxRay> staged;
  staged.reserve(rays.size());
  for (const OrbRay& ray : rays) {
    (void)orb_distance_to_out_mm(orb, ray.position_mm, ray.direction);
    staged.push_back(BoxRay{
        BoxVector3{ray.position_mm.x,
                   ray.position_mm.y,
                   ray.position_mm.z},
        BoxVector3{ray.direction.x,
                   ray.direction.y,
                   ray.direction.z}});
  }
  // Validation above is for Orb; do not apply Box-specific containment.
  return impl_->box_distance_batch(
      staging_box, staged, "orb_exit_main", false);
}

void WebGpuBackend::advance_positions(TrackBatch& tracks, const double dt) {
  tracks.validate();

  // PR 3 deliberately reuses the verified AXPY runtime path. A future
  // resident TrackBatch implementation will fuse or batch these dispatches
  // instead of performing three independent transfers.
  axpy(dt, tracks.direction_x, tracks.position_x);
  axpy(dt, tracks.direction_y, tracks.position_y);
  axpy(dt, tracks.direction_z, tracks.position_z);
}

}  // namespace g4wgpu
