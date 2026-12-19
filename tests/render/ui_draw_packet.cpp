#include "app/UiDrawPacket.h"

namespace {
void customCallback(const ImDrawList*, const ImDrawCmd*) {}

int exercisePacket()
{
  ImDrawList source(ImGui::GetDrawListSharedData());
  ImDrawVert vertex{};
  vertex.pos = ImVec2(12, 34);
  source.VtxBuffer.push_back(vertex);
  source.IdxBuffer.push_back(0);
  ImDrawCmd command{};
  command.TexRef = ImTextureRef(static_cast<ImTextureID>(42));
  command.ElemCount = 1;
  source.CmdBuffer.push_back(command);
  ImDrawData original;
  original.Valid = true;
  original.DisplaySize = ImVec2(320, 240);
  original.FramebufferScale = ImVec2(1, 1);
  original.CmdLists.push_back(&source);
  original.CmdListsCount = 1;
  original.TotalVtxCount = original.TotalIdxCount = 1;

  demo::app::UiDrawPacket packet;
  const auto* copy = packet.capture(original);
  if(!copy || copy->CmdListsCount != 1 || copy->Textures) return 1;
  source.VtxBuffer[0].pos.x = 56;
  source.IdxBuffer[0] = 2;
  source.CmdBuffer[0].TexRef = ImTextureRef(static_cast<ImTextureID>(43));
  const auto* list = copy->CmdLists[0];
  if(list->VtxBuffer[0].pos.x != 12 || list->IdxBuffer[0] != 0 ||
     list->CmdBuffer[0].GetTexID() != static_cast<ImTextureID>(42)) return 2;
  copy = packet.capture(original);
  if(!copy || copy->CmdLists[0]->VtxBuffer[0].pos.x != 56) return 3;
  source.CmdBuffer[0].UserCallback = customCallback;
  if(packet.capture(original)) return 4;
  source.CmdBuffer[0].UserCallback = nullptr;
  ImTextureData pending;
  pending.Status = ImTextureStatus_WantCreate;
  ImVector<ImTextureData*> textures;
  textures.push_back(&pending);
  original.Textures = &textures;
  if(packet.capture(original)) return 5;
  return 0;
}
} // namespace

int main()
{
  ImGui::CreateContext();
  const int result = exercisePacket();
  ImGui::DestroyContext();
  return result;
}
