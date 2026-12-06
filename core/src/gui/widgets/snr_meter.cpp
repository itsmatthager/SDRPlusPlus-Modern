#include <gui/widgets/volume_meter.h>
#include <algorithm>
#include <gui/style.h>

#ifndef IMGUI_DEFINE_MATH_OPERATORS
#define IMGUI_DEFINE_MATH_OPERATORS
#endif
#include <imgui/imgui_internal.h>

namespace ImGui {
    void SNRMeter(float val, const ImVec2& size_arg = ImVec2(0, 0)) {
        ImGuiWindow* window = GetCurrentWindow();
        ImGuiStyle& style = GImGui->Style;

        ImVec2 min = window->DC.CursorPos;
        ImVec2 size = CalcItemSize(size_arg, CalcItemWidth(), 26);
        ImRect bb(min, min + size);

        ImU32 text = ImGui::GetColorU32(ImGuiCol_Text);

        ItemSize(size, style.FramePadding.y);
        if (!ItemAdd(bb, 0)) {
            return;
        }

        val = std::clamp<float>(val, 0.0f, 100.0f);
        float barHeight = 8.0f * style::uiScale;
        float rounding = barHeight * 0.5f;

        char buf[32];
        if (val > 0.5f) {
            snprintf(buf, sizeof(buf), "SNR %d dB", (int)roundf(val));
        }
        else {
            snprintf(buf, sizeof(buf), "SNR --");
        }
        ImVec2 txtSz = ImGui::CalcTextSize(buf);
        float textWidth = std::max<float>(txtSz.x, 62.0f * style::uiScale);
        float barWidth = std::max<float>(20.0f * style::uiScale, size.x - textWidth - (8.0f * style::uiScale));

        float barY = min.y + ((size.y - barHeight) * 0.5f);
        ImVec2 trackMin(min.x, barY);
        ImVec2 trackMax(min.x + barWidth, barY + barHeight);

        ImU32 trackCol = ImGui::GetColorU32(ImGuiCol_FrameBg);
        ImU32 borderCol = ImGui::GetColorU32(ImGuiCol_Border, 0.45f);
        ImVec4 accent = ImGui::GetStyleColorVec4(ImGuiCol_CheckMark);
        if (val >= 30.0f) {
            accent = ImVec4(0.20f, 0.83f, 0.60f, 1.0f);
        }
        else if (val >= 12.0f) {
            accent = ImGui::GetStyleColorVec4(ImGuiCol_PlotLines);
        }
        ImU32 fillCol = ImGui::ColorConvertFloat4ToU32(accent);

        window->DrawList->AddRectFilled(trackMin, trackMax, trackCol, rounding);
        window->DrawList->AddRect(trackMin, trackMax, borderCol, rounding, 0, 1.0f);

        float fillFrac = std::clamp<float>(val / 60.0f, 0.0f, 1.0f);
        float fillWidth = barWidth * fillFrac;
        if (fillWidth > 2.0f) {
            window->DrawList->AddRectFilled(trackMin, ImVec2(min.x + std::max<float>(fillWidth, barHeight), trackMax.y), fillCol, rounding);
        }

        ImVec4 secText = ImGui::GetStyleColorVec4(ImGuiCol_Text);
        secText.w *= 0.85f;
        window->DrawList->AddText(ImVec2(trackMax.x + (8.0f * style::uiScale), min.y + ((size.y - txtSz.y) * 0.5f)), ImGui::ColorConvertFloat4ToU32(secText), buf);
    }
}