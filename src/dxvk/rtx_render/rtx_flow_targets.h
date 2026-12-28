#pragma once

#include <memory>
#include <vector>

#include "../dxvk_buffer.h"
#include "rtx_flow_simulation.h"

namespace dxvk {
  class DxvkDevice;
}

namespace dxvk::flow {

  // The buffers that Flow writes its bricks of smoke and fire to: the renderer's memory, shared with Flow's own Vulkan
  // device on the same GPU, so that the bricks never leave it.
  class FlowTargets {
  public:
    struct Slot {
      Rc<DxvkBuffer> buffer;
      uint64_t id = 0;
    };

    explicit FlowTargets(DxvkDevice* device)
      : m_device(device) { }

    // Returns a buffer of at least that many bytes that nobody holds and no frame in flight reads.
    // Returns none when all are in use, or when memory cannot be shared here (then never again).
    FlowTarget acquire(uint64_t bytes);
    // Lets go of the buffers that nobody holds.
    void trim();
    bool failed() const { return m_failed; }

  private:
    DxvkDevice* m_device;
    std::vector<std::shared_ptr<Slot>> m_slots;
    uint64_t m_nextId = 1;
    bool m_failed = false;
  };

}
