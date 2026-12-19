#pragma once

#include <imgui.h>
#include <cstddef>
#include <memory>
#include <vector>

namespace demo::app {

// Built and destroyed on the UI thread. Reuse list buffers after recording ends.
// Only the vertex, index and command buffers are consumed by the RHI renderer.
class UiDrawPacket final
{
  struct DeleteList {
    void operator()(ImDrawList* list) const { IM_DELETE(list); }
  };
  std::vector<std::unique_ptr<ImDrawList, DeleteList>> lists;
  ImDrawData data;

public:
  ImDrawData* capture(const ImDrawData& source)
  {
    data.Clear();
    if(!source.Valid)
      return nullptr;
    if(source.Textures)
      for(const ImTextureData* texture : *source.Textures)
        if(texture && texture->Status != ImTextureStatus_OK)
          return nullptr;

    const auto& io = ImGui::GetPlatformIO();
    for(const auto* list : source.CmdLists)
      for(const auto& cmd : list->CmdBuffer)
        if(cmd.UserCallback && cmd.UserCallback != io.DrawCallback_ResetRenderState &&
           cmd.UserCallback != io.DrawCallback_SetSamplerLinear &&
           cmd.UserCallback != io.DrawCallback_SetSamplerNearest)
          return nullptr;

    data.DisplayPos = source.DisplayPos;
    data.DisplaySize = source.DisplaySize;
    data.FramebufferScale = source.FramebufferScale;
    data.TotalVtxCount = source.TotalVtxCount;
    data.TotalIdxCount = source.TotalIdxCount;
    data.Textures = nullptr;
    lists.reserve(source.CmdLists.Size);
    for(const auto* original : source.CmdLists)
    {
      const auto index = static_cast<std::size_t>(data.CmdLists.Size);
      const bool reuse = index < lists.size();
      if(!reuse)
        lists.emplace_back(original->CloneOutput());
      auto* copy = lists[index].get();
      if(reuse)
      {
        copy->VtxBuffer = original->VtxBuffer;
        copy->IdxBuffer = original->IdxBuffer;
        copy->CmdBuffer = original->CmdBuffer;
      }
      for(auto& cmd : copy->CmdBuffer)
      {
        cmd.UserCallbackData = nullptr;
        if(!cmd.UserCallback)
          cmd.TexRef = ImTextureRef(cmd.GetTexID());
        else
          cmd.TexRef = ImTextureRef();
      }
      data.CmdLists.push_back(copy);
    }
    data.CmdListsCount = data.CmdLists.Size;
    data.Valid = true;
    return &data;
  }
};
} // namespace demo::app
