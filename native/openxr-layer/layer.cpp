// Capa implícita de OpenXR: añade el kneeboard como capa "quad" en cada fotograma de DCS.
// Actúa en sesiones Direct3D 11 (las que usa DCS) y Direct3D 12 (las que entregan capas como OFXR-Bridge, que se
// ponen entre DCS y esta y convierten la sesión). Si la app no está abierta, no hace nada.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdarg>
#include <vector>
#include <mutex>

#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#define XR_USE_GRAPHICS_API_D3D12
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/openxr_loader_negotiation.h>

#include "../shared/lfkb_shared.h"

#define LAYER_NAME "XR_APILAYER_LAFUNDACION_kneeboard"
#define EXPORT extern "C" __declspec(dllexport)

namespace {

// ---------------------------------------------------------------- registro
FILE* gLog = nullptr;
void logf(const char* fmt, ...) {
  if (!gLog) {
    wchar_t dir[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", dir, MAX_PATH);
    if (!n || n >= MAX_PATH) return;
    wchar_t path[MAX_PATH * 2];
    swprintf(path, MAX_PATH * 2, L"%ls\\LF Kneeboard", dir);
    CreateDirectoryW(path, nullptr);
    wcscat(path, L"\\openxr-layer.log");
    gLog = _wfopen(path, L"w");
    if (!gLog) return;
  }
  SYSTEMTIME st;
  GetLocalTime(&st);
  fprintf(gLog, "[%02d:%02d:%02d] ", st.wHour, st.wMinute, st.wSecond);
  va_list ap;
  va_start(ap, fmt);
  vfprintf(gLog, fmt, ap);
  va_end(ap);
  fputc('\n', gLog);
  fflush(gLog);
}

// ---------------------------------------------------------------- funciones siguientes
PFN_xrGetInstanceProcAddr nextGetInstanceProcAddr = nullptr;
PFN_xrCreateSession nextCreateSession = nullptr;
PFN_xrDestroySession nextDestroySession = nullptr;
PFN_xrEndFrame nextEndFrame = nullptr;
PFN_xrDestroyInstance nextDestroyInstance = nullptr;
PFN_xrEnumerateSwapchainFormats xEnumerateSwapchainFormats = nullptr;
PFN_xrCreateSwapchain xCreateSwapchain = nullptr;
PFN_xrDestroySwapchain xDestroySwapchain = nullptr;
PFN_xrEnumerateSwapchainImages xEnumerateSwapchainImages = nullptr;
PFN_xrAcquireSwapchainImage xAcquireSwapchainImage = nullptr;
PFN_xrWaitSwapchainImage xWaitSwapchainImage = nullptr;
PFN_xrReleaseSwapchainImage xReleaseSwapchainImage = nullptr;
PFN_xrCreateReferenceSpace xCreateReferenceSpace = nullptr;
PFN_xrDestroySpace xDestroySpace = nullptr;
PFN_xrLocateSpace xLocateSpace = nullptr;

XrInstance gInstance = XR_NULL_HANDLE;

// ---------------------------------------------------------------- memoria compartida
HANDLE gMapping = nullptr;
LfkbHeader* gShm = nullptr;
DWORD gLastOpenTry = 0;
DWORD gLastOpenError = 0;
uint32_t gLastHeartbeat = 0;
DWORD gHeartbeatChangedAt = 0;

bool openShared() {
  if (gShm) return true;
  DWORD now = GetTickCount();
  if (now - gLastOpenTry < 2000) return false;
  gLastOpenTry = now;
  // LFKB_SHM_NAME solo lo pone el banco de pruebas (así no se cruza con la app instalada si está abierta).
  wchar_t name[128];
  DWORD nn = GetEnvironmentVariableW(L"LFKB_SHM_NAME", name, 128);
  gMapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, (nn && nn < 128) ? name : LFKB_SHM_NAME);
  if (!gMapping) {
    // Se anota el motivo una vez (y otra si cambia), para poder diagnosticar sin llenar el registro.
    DWORD err = GetLastError();
    if (err != gLastOpenError) {
      gLastOpenError = err;
      if (err == ERROR_FILE_NOT_FOUND) {
        logf("Sin conexión: LF Kneeboard no está abierto (se reintenta cada 2 s)");
      } else if (err == ERROR_ACCESS_DENIED) {
        logf("Sin conexión: permiso denegado (error 5). LF Kneeboard y DCS se ejecutan con permisos distintos: "
             "abre los dos como administrador o ninguno");
      } else {
        logf("Sin conexión con LF Kneeboard (error %lu)", err);
      }
    }
    return false;
  }
  void* p = MapViewOfFile(gMapping, FILE_MAP_ALL_ACCESS, 0, 0, LFKB_TOTAL_BYTES);
  if (!p) {
    CloseHandle(gMapping);
    gMapping = nullptr;
    return false;
  }
  gShm = static_cast<LfkbHeader*>(p);
  if (gShm->magic != LFKB_MAGIC || gShm->version != LFKB_VERSION) {
    logf("Memoria compartida con versión distinta (%08x/%u)", gShm->magic, gShm->version);
    UnmapViewOfFile(p);
    CloseHandle(gMapping);
    gShm = nullptr;
    gMapping = nullptr;
    return false;
  }
  gLastOpenError = 0;
  logf("Conectado con LF Kneeboard");
  return true;
}

bool appAlive() {
  DWORD now = GetTickCount();
  if (gShm->heartbeat != gLastHeartbeat) {
    gLastHeartbeat = gShm->heartbeat;
    gHeartbeatChangedAt = now;
  }
  return now - gHeartbeatChangedAt < 3000;
}

// ---------------------------------------------------------------- matemáticas
struct V3 { float x, y, z; };
V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

XrQuaternionf qmul(XrQuaternionf a, XrQuaternionf b) {
  return {
    a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
    a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
    a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
    a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
  };
}
XrQuaternionf qaxis(float ax, float ay, float az, float deg) {
  float h = deg * 3.14159265f / 360.0f;
  float s = std::sin(h);
  return {ax * s, ay * s, az * s, std::cos(h)};
}
V3 qrot(XrQuaternionf q, V3 v) {
  V3 u{q.x, q.y, q.z};
  V3 t = V3{u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x} * 2.0f;
  V3 c{u.y * t.z - u.z * t.y, u.z * t.x - u.x * t.z, u.x * t.y - u.y * t.x};
  return v + t * q.w + c;
}

// ---------------------------------------------------------------- subida de imágenes en Direct3D 12
// En D3D12 no hay UpdateSubresource: la imagen se copia a un búfer de subida y de ahí a la textura con una lista de
// comandos. Tres huecos por turnos, para no pisar uno que la tarjeta todavía está leyendo ni hacer esperar a DCS.
template <typename T>
void drop(T*& p) {
  if (p) p->Release();
  p = nullptr;
}

struct Uploader12 {
  struct Slot {
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12Resource* buffer = nullptr;
    uint8_t* mapped = nullptr;
    UINT64 size = 0;
    UINT64 fence = 0;
  };
  ID3D12Device* device = nullptr;
  ID3D12CommandQueue* queue = nullptr;
  ID3D12GraphicsCommandList* list = nullptr;
  ID3D12Fence* fence = nullptr;
  HANDLE event = nullptr;
  UINT64 value = 0;
  Slot slots[3];
  int next = 0;

  bool init(ID3D12Device* d, ID3D12CommandQueue* q) {
    device = d;
    queue = q;
    device->AddRef();
    queue->AddRef();
    for (auto& s : slots) {
      if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.alloc)))) return false;
    }
    if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slots[0].alloc, nullptr, IID_PPV_ARGS(&list)))) return false;
    list->Close();
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return false;
    event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return event != nullptr;
  }

  // ¿Se puede escribir ya en el hueco que toca? Si no, la imagen se queda para el siguiente fotograma.
  bool ready() const { return fence->GetCompletedValue() >= slots[next].fence; }

  // Espera a que la tarjeta acabe con todo lo enviado (antes de destruir texturas o búferes).
  void waitIdle() {
    if (!fence || !event || fence->GetCompletedValue() >= value) return;
    if (SUCCEEDED(fence->SetEventOnCompletion(value, event))) WaitForSingleObject(event, 1000);
  }

  bool reserve(Slot& s, UINT64 bytes) {
    if (s.buffer && s.size >= bytes) return true;
    drop(s.buffer);
    s.mapped = nullptr;
    s.size = 0;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                                               nullptr, IID_PPV_ARGS(&s.buffer)))) return false;
    D3D12_RANGE none{0, 0};
    void* ptr = nullptr;
    if (FAILED(s.buffer->Map(0, &none, &ptr))) {
      drop(s.buffer);
      return false;
    }
    s.mapped = static_cast<uint8_t*>(ptr);
    s.size = bytes;
    return true;
  }

  // Copia «data» (BGRA o RGBA, filas seguidas) a la textura. OpenXR la entrega y la quiere de vuelta en RENDER_TARGET.
  bool copy(ID3D12Resource* texture, const uint8_t* data, uint32_t w, uint32_t h, DXGI_FORMAT format) {
    Slot& s = slots[next];
    const UINT pitch = (w * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(UINT)(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    if (!reserve(s, (UINT64)pitch * h)) return false;
    for (uint32_t y = 0; y < h; y++) memcpy(s.mapped + (size_t)y * pitch, data + (size_t)y * w * 4, (size_t)w * 4);
    if (FAILED(s.alloc->Reset()) || FAILED(list->Reset(s.alloc, nullptr))) return false;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = texture;
    b.Transition.Subresource = 0;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = texture;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION from{};
    from.pResource = s.buffer;
    from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    from.PlacedFootprint.Footprint = {format, w, h, 1, pitch};
    list->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    list->ResourceBarrier(1, &b);
    if (FAILED(list->Close())) return false;
    ID3D12CommandList* lists[] = {list};
    queue->ExecuteCommandLists(1, lists);
    s.fence = ++value;
    queue->Signal(fence, value);
    next = (next + 1) % 3;
    return true;
  }

  ~Uploader12() {
    waitIdle();
    for (auto& s : slots) {
      drop(s.buffer);
      drop(s.alloc);
    }
    drop(list);
    drop(fence);
    if (event) CloseHandle(event);
    drop(queue);
    drop(device);
  }
};

// ---------------------------------------------------------------- estado de sesión
struct ViewState {
  XrSwapchain swapchain = XR_NULL_HANDLE;
  std::vector<IUnknown*> images;  // ID3D11Texture2D* o ID3D12Resource*, según la sesión
  uint32_t w = 0, h = 0;
  uint32_t lastSeq = 0xFFFFFFFF;
  bool hasImage = false;
  float zoom = 1.0f;
  float appear = 0.0f;  // 0 = guardado, 1 = fuera del todo (animación al sacarlo)
};

struct Session {
  XrSession handle = XR_NULL_HANDLE;
  ID3D11Device* device = nullptr;
  ID3D11DeviceContext* context = nullptr;
  Uploader12* d12 = nullptr;  // solo en sesiones Direct3D 12
  XrSpace local = XR_NULL_HANDLE;
  XrSpace view = XR_NULL_HANDLE;
  int64_t format = 0;
  bool swizzle = false;
  ViewState views[LFKB_MAX_VIEWS];
  XrPosef origin{{0, 0, 0, 1}, {0, 0, 0}};
  uint32_t lastRecenter = 0;
  std::vector<uint8_t> scratch;
  XrSwapchain reticle = XR_NULL_HANDLE;
  bool reticleReady = false;
};

const uint32_t RETICLE_PX = 64;

// Cruz roja con borde oscuro (BGRA premultiplicado), dibujada una vez.
void makeReticle(std::vector<uint8_t>& px, bool rgba) {
  const int n = (int)RETICLE_PX, c = n / 2;
  px.assign((size_t)n * n * 4, 0);
  for (int y = 0; y < n; y++) {
    for (int x = 0; x < n; x++) {
      int dx = std::abs(x - c), dy = std::abs(y - c);
      bool arm = (dx <= 1 && dy >= 7 && dy <= 29) || (dy <= 1 && dx >= 7 && dx <= 29);
      bool dot = dx <= 1 && dy <= 1;
      bool edge = (dx <= 3 && dy >= 5 && dy <= 31) || (dy <= 3 && dx >= 5 && dx <= 31) || (dx <= 3 && dy <= 3);
      uint8_t* p = &px[((size_t)y * n + x) * 4];
      if (arm || dot) {
        uint8_t r = 255, g = 45, b = 85;
        p[0] = rgba ? r : b; p[1] = g; p[2] = rgba ? b : r; p[3] = 255;
      } else if (edge) {
        p[0] = 0; p[1] = 0; p[2] = 0; p[3] = 150;
      }
    }
  }
}
Session* gSession = nullptr;
std::mutex gMutex;

void destroyReticle(Session* s) {
  if (s->reticle) xDestroySwapchain(s->reticle);
  s->reticle = XR_NULL_HANDLE;
  s->reticleReady = false;
}

void destroyViews(Session* s) {
  if (s->d12) s->d12->waitIdle();
  destroyReticle(s);
  for (auto& v : s->views) {
    if (v.swapchain) xDestroySwapchain(v.swapchain);
    v = ViewState{};
  }
}

void destroySession(Session* s) {
  if (!s) return;
  destroyViews(s);
  if (s->local) xDestroySpace(s->local);
  if (s->view) xDestroySpace(s->view);
  delete s->d12;
  if (s->context) s->context->Release();
  if (s->device) s->device->Release();
  delete s;
}

// Texturas de una swapchain, en el tipo de la API gráfica de la sesión.
std::vector<IUnknown*> swapchainTextures(Session* s, XrSwapchain sc) {
  uint32_t n = 0;
  std::vector<IUnknown*> out;
  if (XR_FAILED(xEnumerateSwapchainImages(sc, 0, &n, nullptr)) || !n) return out;
  if (s->d12) {
    std::vector<XrSwapchainImageD3D12KHR> imgs(n, XrSwapchainImageD3D12KHR{XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
    if (XR_SUCCEEDED(xEnumerateSwapchainImages(sc, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data())))) {
      for (auto& i : imgs) out.push_back(i.texture);
    }
  } else {
    std::vector<XrSwapchainImageD3D11KHR> imgs(n, XrSwapchainImageD3D11KHR{XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
    if (XR_SUCCEEDED(xEnumerateSwapchainImages(sc, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data())))) {
      for (auto& i : imgs) out.push_back(i.texture);
    }
  }
  return out;
}

bool writeTexture(Session* s, IUnknown* texture, const uint8_t* data, uint32_t w, uint32_t h) {
  if (!texture) return false;
  if (s->d12) return s->d12->copy(static_cast<ID3D12Resource*>(texture), data, w, h, (DXGI_FORMAT)s->format);
  s->context->UpdateSubresource(static_cast<ID3D11Texture2D*>(texture), 0, nullptr, data, w * 4, 0);
  return true;
}

bool pickFormat(Session* s) {
  uint32_t count = 0;
  if (XR_FAILED(xEnumerateSwapchainFormats(s->handle, 0, &count, nullptr)) || !count) return false;
  std::vector<int64_t> formats(count);
  xEnumerateSwapchainFormats(s->handle, count, &count, formats.data());
  const int64_t prefs[] = {DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM,
                           DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM};
  for (int64_t p : prefs) {
    for (int64_t f : formats) {
      if (f == p) {
        s->format = f;
        s->swizzle = (f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_R8G8B8A8_UNORM);
        logf("Formato de swapchain: %lld%s", (long long)f, s->swizzle ? " (con conversión RGBA)" : "");
        return true;
      }
    }
  }
  logf("El runtime no ofrece formatos BGRA/RGBA de 8 bits");
  return false;
}

bool ensureSwapchain(Session* s, ViewState& v, uint32_t w, uint32_t h) {
  if (v.swapchain && v.w == w && v.h == h) return true;
  if (v.swapchain) {
    if (s->d12) s->d12->waitIdle();
    xDestroySwapchain(v.swapchain);
    v = ViewState{};
  }
  if (!s->format && !pickFormat(s)) return false;
  XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
  ci.usageFlags = XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
  ci.format = s->format;
  ci.sampleCount = 1;
  ci.width = w;
  ci.height = h;
  ci.faceCount = 1;
  ci.arraySize = 1;
  ci.mipCount = 1;
  XrResult r = xCreateSwapchain(s->handle, &ci, &v.swapchain);
  if (XR_FAILED(r)) {
    logf("xrCreateSwapchain falló (%d)", r);
    v.swapchain = XR_NULL_HANDLE;
    return false;
  }
  v.images = swapchainTextures(s, v.swapchain);
  v.w = w;
  v.h = h;
  logf("Swapchain %ux%u creada (%u imágenes)", w, h, (unsigned)v.images.size());
  return true;
}

// Devuelve false si esta vez no se ha podido (se reintenta en el siguiente fotograma).
bool upload(Session* s, ViewState& v, const uint8_t* src) {
  uint32_t index = 0;
  if (s->d12 && !s->d12->ready()) return false;
  if (XR_FAILED(xAcquireSwapchainImage(v.swapchain, nullptr, &index))) return false;
  bool done = false;
  XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
  wi.timeout = 50000000;  // 50 ms
  if (XR_SUCCEEDED(xWaitSwapchainImage(v.swapchain, &wi))) {
    const uint8_t* data = src;
    if (s->swizzle) {
      size_t bytes = (size_t)v.w * v.h * 4;
      s->scratch.resize(bytes);
      for (size_t i = 0; i < bytes; i += 4) {
        s->scratch[i] = src[i + 2];
        s->scratch[i + 1] = src[i + 1];
        s->scratch[i + 2] = src[i];
        s->scratch[i + 3] = src[i + 3];
      }
      data = s->scratch.data();
    }
    done = index < v.images.size() && writeTexture(s, v.images[index], data, v.w, v.h);
    if (done) v.hasImage = true;
  }
  XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
  xReleaseSwapchainImage(v.swapchain, &ri);
  return done;
}

bool locateHead(Session* s, XrTime time, XrPosef* out) {
  XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
  if (XR_FAILED(xLocateSpace(s->view, s->local, time, &loc))) return false;
  const XrSpaceLocationFlags need = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
  if ((loc.locationFlags & need) != need) return false;
  *out = loc.pose;
  return true;
}

// Cada 10 s, con la app conectada: fotogramas de DCS, imágenes subidas y lo que tarda la capa en el hilo de
// render de DCS (para saber si el kneeboard le quita rendimiento).
struct PerfStats {
  LARGE_INTEGER freq{}, since{};
  uint32_t frames = 0, uploads = 0;
  double totalMs = 0, maxMs = 0, uploadMs = 0, maxUploadMs = 0;
} gPerf;

double msSince(const LARGE_INTEGER& a) {
  LARGE_INTEGER b;
  QueryPerformanceCounter(&b);
  return (double)(b.QuadPart - a.QuadPart) * 1000.0 / (double)gPerf.freq.QuadPart;
}

// Prepara las capas del kneeboard. Devuelve cuántas se han rellenado.
uint32_t buildLayers(Session* s, XrTime displayTime, XrCompositionLayerQuad* quads) {
  if (!openShared() || !appAlive()) return 0;
  gShm->layerAlive++;

  XrPosef head;
  bool haveHead = locateHead(s, displayTime, &head);

  if (gShm->recenterSeq != s->lastRecenter) {
    s->lastRecenter = gShm->recenterSeq;
    if (haveHead) {
      // Nuevo origen: posición de la cabeza y solo su guiñada.
      V3 fwd = qrot(head.orientation, {0, 0, -1});
      float yaw = std::atan2(-fwd.x, -fwd.z) * 180.0f / 3.14159265f;
      s->origin.position = head.position;
      s->origin.orientation = qaxis(0, 1, 0, yaw);
      logf("Recentrado (guiñada %.1f°)", yaw);
    }
  }

  uint32_t used = 0;
  uint32_t count = gShm->viewCount < LFKB_MAX_VIEWS ? gShm->viewCount : LFKB_MAX_VIEWS;
  for (uint32_t i = 0; i < count; i++) {
    LfkbView& cfg = gShm->views[i];
    ViewState& v = s->views[i];
    if (!cfg.visible || !cfg.width || !cfg.height || cfg.width > LFKB_MAX_W || cfg.height > LFKB_MAX_H) {
      cfg.gazed = 0;
      // Guardado: la próxima vez que se saque empieza igual que la primera (tamaño normal y animación de entrada).
      v.zoom = 1.0f;
      v.appear = 0.0f;
      continue;
    }
    if (!ensureSwapchain(s, v, cfg.width, cfg.height)) continue;
    uint32_t seq = cfg.seq;
    if (seq != v.lastSeq) {
      MemoryBarrier();
      LARGE_INTEGER u0;
      QueryPerformanceCounter(&u0);
      if (upload(s, v, lfkbSlot(gShm, i, cfg.front & 1u))) {
        v.lastSeq = seq;
        double ms = msSince(u0);
        gPerf.uploads++;
        gPerf.uploadMs += ms;
        if (ms > gPerf.maxUploadMs) gPerf.maxUploadMs = ms;
      }
    }
    if (!v.hasImage) continue;

    XrQuaternionf rot = qmul(qmul(qaxis(0, 1, 0, cfg.rotDeg[0]), qaxis(1, 0, 0, cfg.rotDeg[1])), qaxis(0, 0, 1, cfg.rotDeg[2]));
    XrQuaternionf orient = qmul(s->origin.orientation, rot);
    V3 offset = qrot(s->origin.orientation, {cfg.pos[0], cfg.pos[1], cfg.pos[2]});
    V3 center = V3{s->origin.position.x, s->origin.position.y, s->origin.position.z} + offset;

    float baseW = cfg.widthM > 0.05f ? cfg.widthM : 0.25f;
    float baseH = baseW * (float)cfg.height / (float)cfg.width;

    // ¿Lo está mirando? Rayo desde la cabeza contra el plano del kneeboard.
    bool gazed = false;
    if (haveHead) {
      V3 p{head.position.x, head.position.y, head.position.z};
      V3 f = qrot(head.orientation, {0, 0, -1});
      V3 n = qrot(orient, {0, 0, 1});
      float den = dot(f, n);
      if (std::fabs(den) > 1e-4f) {
        float t = dot(center - p, n) / den;
        if (t > 0) {
          V3 hit = p + f * t - center;
          float lx = dot(hit, qrot(orient, {1, 0, 0}));
          float ly = dot(hit, qrot(orient, {0, 1, 0}));
          gazed = std::fabs(lx) < baseW * v.zoom * 0.55f && std::fabs(ly) < baseH * v.zoom * 0.55f;
        }
      }
    }
    cfg.gazed = gazed ? 1u : 0u;
    float target = (cfg.gazeZoom && gazed && cfg.zoomScale > 1.0f) ? cfg.zoomScale : 1.0f;
    v.zoom += (target - v.zoom) * 0.15f;
    // Al sacarlo sube unos centímetros y crece un poco hasta su sitio (unos 0,25 s).
    v.appear += (1.0f - v.appear) * 0.18f;
    if (v.appear > 0.999f) v.appear = 1.0f;
    float rise = (1.0f - v.appear);
    center = center - qrot(orient, {0, 1, 0}) * (0.06f * rise);
    float grow = 0.94f + 0.06f * v.appear;

    XrCompositionLayerQuad& q = quads[used++];
    q = XrCompositionLayerQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    q.space = s->local;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = v.swapchain;
    q.subImage.imageRect = {{0, 0}, {(int32_t)v.w, (int32_t)v.h}};
    q.subImage.imageArrayIndex = 0;
    q.pose.orientation = orient;
    q.pose.position = {center.x, center.y, center.z};
    q.size = {baseW * v.zoom * grow, baseH * v.zoom * grow};
  }
  // Cruz en el centro de la vista (ligada a la cabeza).
  if (gShm->reticle) {
    if (!s->reticle) {
      XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
      ci.usageFlags = XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
      if (!s->format) pickFormat(s);
      ci.format = s->format;
      ci.sampleCount = 1;
      ci.width = RETICLE_PX;
      ci.height = RETICLE_PX;
      ci.faceCount = 1;
      ci.arraySize = 1;
      ci.mipCount = 1;
      if (s->format && XR_SUCCEEDED(xCreateSwapchain(s->handle, &ci, &s->reticle))) {
        if (s->d12) s->d12->waitIdle();  // solo la primera vez: la cruz se sube una vez y no se puede saltar
        std::vector<IUnknown*> imgs = swapchainTextures(s, s->reticle);
        std::vector<uint8_t> px;
        makeReticle(px, s->swizzle);
        uint32_t index = 0;
        if (XR_SUCCEEDED(xAcquireSwapchainImage(s->reticle, nullptr, &index))) {
          XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
          wi.timeout = 50000000;
          if (XR_SUCCEEDED(xWaitSwapchainImage(s->reticle, &wi))) {
            s->reticleReady = index < imgs.size() && writeTexture(s, imgs[index], px.data(), RETICLE_PX, RETICLE_PX);
          }
          XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
          xReleaseSwapchainImage(s->reticle, &ri);
        }
        logf("Cruz del centro preparada");
      } else {
        s->reticle = XR_NULL_HANDLE;
      }
    }
    if (s->reticleReady) {
      XrCompositionLayerQuad& q = quads[used++];
      q = XrCompositionLayerQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
      q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
      q.space = s->view;
      q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
      q.subImage.swapchain = s->reticle;
      q.subImage.imageRect = {{0, 0}, {(int32_t)RETICLE_PX, (int32_t)RETICLE_PX}};
      q.pose.orientation.w = 1;
      q.pose.position = {0, 0, -0.8f};
      q.size = {0.045f, 0.045f};
    }
  }
  return used;
}

// ---------------------------------------------------------------- funciones interceptadas
XRAPI_ATTR XrResult XRAPI_CALL hookCreateSession(XrInstance instance, const XrSessionCreateInfo* info, XrSession* session) {
  XrResult r = nextCreateSession(instance, info, session);
  if (XR_FAILED(r)) return r;
  const XrGraphicsBindingD3D11KHR* d3d = nullptr;
  const XrGraphicsBindingD3D12KHR* d3d12 = nullptr;
  const char* other = "sin API gráfica";
  for (auto* it = static_cast<const XrBaseInStructure*>(info->next); it; it = it->next) {
    if (it->type == XR_TYPE_GRAPHICS_BINDING_D3D11_KHR) d3d = reinterpret_cast<const XrGraphicsBindingD3D11KHR*>(it);
    if (it->type == XR_TYPE_GRAPHICS_BINDING_D3D12_KHR) d3d12 = reinterpret_cast<const XrGraphicsBindingD3D12KHR*>(it);
    if (it->type == XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR) other = "Vulkan";
    if (it->type == XR_TYPE_GRAPHICS_BINDING_OPENGL_WIN32_KHR) other = "OpenGL";
  }
  if (!d3d && !d3d12) {
    logf("Sesión sin Direct3D 11 ni 12 (%s): el kneeboard no se mostrará en esta sesión", other);
    return r;
  }
  std::lock_guard<std::mutex> lock(gMutex);
  destroySession(gSession);
  gSession = nullptr;
  Session* s = new Session();
  s->handle = *session;
  if (d3d) {
    s->device = d3d->device;
    s->device->AddRef();
    s->device->GetImmediateContext(&s->context);
  } else {
    s->d12 = new Uploader12();
    if (!s->d12->init(d3d12->device, d3d12->queue)) {
      logf("No se pudo preparar Direct3D 12: el kneeboard no se mostrará en esta sesión");
      destroySession(s);
      return r;
    }
  }
  XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
  rs.poseInReferenceSpace.orientation.w = 1;
  rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
  xCreateReferenceSpace(*session, &rs, &s->local);
  rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
  xCreateReferenceSpace(*session, &rs, &s->view);
  gSession = s;
  logf(s->d12 ? "Sesión D3D12 creada (hay otra capa entre DCS y el kneeboard)" : "Sesión D3D11 creada");
  return r;
}

XRAPI_ATTR XrResult XRAPI_CALL hookDestroySession(XrSession session) {
  {
    std::lock_guard<std::mutex> lock(gMutex);
    if (gSession && gSession->handle == session) {
      destroySession(gSession);
      gSession = nullptr;
      logf("Sesión cerrada");
    }
  }
  return nextDestroySession(session);
}

void perfFrame(double ms) {
  if (!gShm) {  // sin la app no se mide ni se anota nada
    QueryPerformanceCounter(&gPerf.since);
    return;
  }
  gPerf.frames++;
  gPerf.totalMs += ms;
  if (ms > gPerf.maxMs) gPerf.maxMs = ms;
  double elapsed = msSince(gPerf.since);
  if (elapsed >= 10000.0) {
    logf("Rendimiento: DCS a %.0f fps; %.1f imágenes/s del kneeboard; la capa tarda %.2f ms de media por fotograma (máx. %.2f ms), "
         "subir una imagen %.2f ms (máx. %.2f ms)",
         gPerf.frames * 1000.0 / elapsed, gPerf.uploads * 1000.0 / elapsed, gPerf.totalMs / gPerf.frames, gPerf.maxMs,
         gPerf.uploads ? gPerf.uploadMs / gPerf.uploads : 0.0, gPerf.maxUploadMs);
    LARGE_INTEGER f = gPerf.freq;
    gPerf = PerfStats{};
    gPerf.freq = f;
    QueryPerformanceCounter(&gPerf.since);
  }
}

XRAPI_ATTR XrResult XRAPI_CALL hookEndFrame(XrSession session, const XrFrameEndInfo* info) {
  Session* s = gSession;
  if (!s || s->handle != session || !info) return nextEndFrame(session, info);
  if (!gPerf.freq.QuadPart) {
    QueryPerformanceFrequency(&gPerf.freq);
    QueryPerformanceCounter(&gPerf.since);
  }
  LARGE_INTEGER t0;
  QueryPerformanceCounter(&t0);
  XrCompositionLayerQuad quads[LFKB_MAX_VIEWS + 1];
  uint32_t added = buildLayers(s, info->displayTime, quads);
  perfFrame(msSince(t0));
  if (!added) return nextEndFrame(session, info);
  std::vector<const XrCompositionLayerBaseHeader*> layers(info->layers, info->layers + info->layerCount);
  for (uint32_t i = 0; i < added; i++) layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quads[i]));
  XrFrameEndInfo copy = *info;
  copy.layerCount = (uint32_t)layers.size();
  copy.layers = layers.data();
  return nextEndFrame(session, &copy);
}

XRAPI_ATTR XrResult XRAPI_CALL hookDestroyInstance(XrInstance instance) {
  {
    std::lock_guard<std::mutex> lock(gMutex);
    destroySession(gSession);
    gSession = nullptr;
  }
  gInstance = XR_NULL_HANDLE;
  return nextDestroyInstance(instance);
}

XRAPI_ATTR XrResult XRAPI_CALL layerGetInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* fn) {
  if (!name || !fn) return XR_ERROR_VALIDATION_FAILURE;
  // Hay capas (OFXR-Bridge) que preguntan por funciones antes de crear la instancia: todavía no se sabe cuál es la
  // siguiente de la cadena. Sin esta comprobación se llamaba a una dirección 0 y DCS se cerraba al entrar en VR.
  if (!nextGetInstanceProcAddr) {
    *fn = nullptr;
    return XR_ERROR_HANDLE_INVALID;
  }
  XrResult r = nextGetInstanceProcAddr(instance, name, fn);
  if (XR_FAILED(r) || !*fn) return r;
  if (!strcmp(name, "xrGetInstanceProcAddr")) {
    *fn = reinterpret_cast<PFN_xrVoidFunction>(layerGetInstanceProcAddr);
  } else if (!strcmp(name, "xrCreateSession")) {
    nextCreateSession = reinterpret_cast<PFN_xrCreateSession>(*fn);
    *fn = reinterpret_cast<PFN_xrVoidFunction>(hookCreateSession);
  } else if (!strcmp(name, "xrDestroySession")) {
    nextDestroySession = reinterpret_cast<PFN_xrDestroySession>(*fn);
    *fn = reinterpret_cast<PFN_xrVoidFunction>(hookDestroySession);
  } else if (!strcmp(name, "xrEndFrame")) {
    nextEndFrame = reinterpret_cast<PFN_xrEndFrame>(*fn);
    *fn = reinterpret_cast<PFN_xrVoidFunction>(hookEndFrame);
  } else if (!strcmp(name, "xrDestroyInstance")) {
    nextDestroyInstance = reinterpret_cast<PFN_xrDestroyInstance>(*fn);
    *fn = reinterpret_cast<PFN_xrVoidFunction>(hookDestroyInstance);
  }
  return r;
}

template <typename T>
void load(XrInstance inst, const char* name, T& out) {
  PFN_xrVoidFunction f = nullptr;
  nextGetInstanceProcAddr(inst, name, &f);
  out = reinterpret_cast<T>(f);
}

XRAPI_ATTR XrResult XRAPI_CALL layerCreateApiLayerInstance(const XrInstanceCreateInfo* info, const XrApiLayerCreateInfo* layerInfo, XrInstance* instance) {
  if (!layerInfo || !layerInfo->nextInfo || !layerInfo->nextInfo->nextGetInstanceProcAddr || !layerInfo->nextInfo->nextCreateApiLayerInstance) {
    return XR_ERROR_INITIALIZATION_FAILED;
  }
  nextGetInstanceProcAddr = layerInfo->nextInfo->nextGetInstanceProcAddr;
  XrApiLayerCreateInfo nextLayerInfo = *layerInfo;
  nextLayerInfo.nextInfo = layerInfo->nextInfo->next;
  XrResult r = layerInfo->nextInfo->nextCreateApiLayerInstance(info, &nextLayerInfo, instance);
  if (XR_FAILED(r)) return r;
  gInstance = *instance;
  load(gInstance, "xrCreateSession", nextCreateSession);
  load(gInstance, "xrDestroySession", nextDestroySession);
  load(gInstance, "xrEndFrame", nextEndFrame);
  load(gInstance, "xrDestroyInstance", nextDestroyInstance);
  load(gInstance, "xrEnumerateSwapchainFormats", xEnumerateSwapchainFormats);
  load(gInstance, "xrCreateSwapchain", xCreateSwapchain);
  load(gInstance, "xrDestroySwapchain", xDestroySwapchain);
  load(gInstance, "xrEnumerateSwapchainImages", xEnumerateSwapchainImages);
  load(gInstance, "xrAcquireSwapchainImage", xAcquireSwapchainImage);
  load(gInstance, "xrWaitSwapchainImage", xWaitSwapchainImage);
  load(gInstance, "xrReleaseSwapchainImage", xReleaseSwapchainImage);
  load(gInstance, "xrCreateReferenceSpace", xCreateReferenceSpace);
  load(gInstance, "xrDestroySpace", xDestroySpace);
  load(gInstance, "xrLocateSpace", xLocateSpace);
  char exe[MAX_PATH] = {0};
  GetModuleFileNameA(nullptr, exe, MAX_PATH);
  logf("Instancia OpenXR creada en %s (%s)", exe, info->applicationInfo.applicationName);
  HANDLE tok = nullptr;
  if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
    TOKEN_ELEVATION el{};
    DWORD n = 0;
    if (GetTokenInformation(tok, TokenElevation, &el, sizeof(el), &n)) {
      logf("DCS %s", el.TokenIsElevated ? "se ejecuta como administrador" : "se ejecuta sin elevar");
    }
    CloseHandle(tok);
  }
  return r;
}

}  // namespace

EXPORT XrResult XRAPI_CALL xrNegotiateLoaderApiLayerInterface(const XrNegotiateLoaderInfo* loaderInfo, const char* layerName, XrNegotiateApiLayerRequest* req) {
  if (!loaderInfo || !req || loaderInfo->structType != XR_LOADER_INTERFACE_STRUCT_LOADER_INFO ||
      req->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST) {
    return XR_ERROR_INITIALIZATION_FAILED;
  }
  if (layerName && strcmp(layerName, LAYER_NAME) != 0) return XR_ERROR_INITIALIZATION_FAILED;
  if (loaderInfo->minInterfaceVersion > XR_CURRENT_LOADER_API_LAYER_VERSION ||
      loaderInfo->maxInterfaceVersion < XR_CURRENT_LOADER_API_LAYER_VERSION) {
    return XR_ERROR_INITIALIZATION_FAILED;
  }
  req->layerInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
  req->layerApiVersion = XR_MAKE_VERSION(1, 0, 0);
  req->getInstanceProcAddr = layerGetInstanceProcAddr;
  req->createApiLayerInstance = layerCreateApiLayerInstance;
  return XR_SUCCESS;
}
