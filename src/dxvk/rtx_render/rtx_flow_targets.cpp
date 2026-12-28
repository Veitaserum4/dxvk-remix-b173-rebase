#include "rtx_flow_targets.h"

#include <algorithm>

#include <windows.h>

#include "../dxvk_device.h"

namespace dxvk::flow {

  namespace {
    // As many as a step being written, the ones read back or built and the frames in flight hold at once.
    constexpr size_t kMostSlots = 14;

    bool isFree(const std::shared_ptr<FlowTargets::Slot>& slot) {
      return slot.use_count() == 1 && !slot->buffer->isInUse();
    }
  }

  void FlowTargets::trim() {
    m_slots.erase(std::remove_if(m_slots.begin(), m_slots.end(), isFree), m_slots.end());
  }

  FlowTarget FlowTargets::acquire(uint64_t bytes) {
    if (m_failed) {
      return {};
    }
    bytes = align(bytes, 65536);
    m_slots.erase(std::remove_if(m_slots.begin(), m_slots.end(), [&](const std::shared_ptr<Slot>& slot) {
      return isFree(slot) && slot->buffer->info().size != bytes;
    }), m_slots.end());

    auto found = std::find_if(m_slots.begin(), m_slots.end(), isFree);
    if (found == m_slots.end()) {
      if (m_slots.size() >= kMostSlots) {
        return {};
      }
      DxvkBufferCreateInfo info;
      info.size = bytes;
      info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
      info.stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
      info.access = VK_ACCESS_SHADER_READ_BIT;
      info.sharing.mode = DxvkSharedHandleMode::Export;
      info.sharing.type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
      auto slot = std::make_shared<Slot>();
      slot->id = m_nextId++;
      try {
        if (!m_device->extensions().khrExternalMemoryWin32) {
          throw DxvkError("The device has no VK_KHR_external_memory_win32.");
        }
        slot->buffer = m_device->createBuffer(info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXBuffer, "Flow bricks");
        const HANDLE handle = slot->buffer->sharedHandle();
        if (handle == nullptr || handle == INVALID_HANDLE_VALUE) {
          throw DxvkError("The buffer has no shared handle.");
        }
        CloseHandle(handle);
      } catch (const DxvkError& e) {
        Logger::warn(str::format("[Flow] The smoke goes through system memory: ", e.message()));
        m_failed = true;
        return {};
      }
      m_slots.push_back(std::move(slot));
      found = std::prev(m_slots.end());
    }

    FlowTarget target;
    target.id = (*found)->id;
    target.bytes = bytes;
    target.owner = *found;
    target.open = [buffer = (*found)->buffer](std::function<void(bool)>& after) -> uint64_t {
      const HANDLE handle = buffer->sharedHandle();
      if (handle == nullptr || handle == INVALID_HANDLE_VALUE) {
        return 0;
      }
      // Importing does not take the handle, so it is closed once Flow has the memory.
      after = [handle](bool) { CloseHandle(handle); };
      return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(handle));
    };
    return target;
  }

}
