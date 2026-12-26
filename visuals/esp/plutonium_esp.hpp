#pragma once
#include "visuals/ui/plutonium_ui.hpp"
#include "features/features.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cfloat>

namespace so2::plutonium {
// Drawing rules ported from Plutonium gui/esp.h. Shared by both entity paths
// and the menu preview, so the preview uses the actual ESP renderer.
inline ImU32 opacity(ImU32 c,float alpha) {
    return (c&~IM_COL32_A_MASK)|IM_COL32(0,0,0,int(std::clamp(alpha,0.f,1.f)*255.f));
}
inline void text(ImDrawList* dl,ImFont* font,float size,ImVec2 p,ImU32 color,const char* value) {
    const ImU32 shadow=color&IM_COL32_A_MASK;
    dl->AddText(font,size,{p.x+1.f,p.y+1.f},shadow,value);
    dl->AddText(font,size,p,color,value);
}
inline void box(ImDrawList* dl,ImVec2 a,ImVec2 b,ImU32 color,const Config& cfg) {
    if(!cfg.esp_box && !cfg.esp_head_dot) return;
    const float alpha=((color>>IM_COL32_A_SHIFT)&255)/255.f;
    const float thickness=.5f+(cfg.esp_thickness-1.f)/10.f;
    if(cfg.esp_box) {
        if(cfg.esp_gradient) dl->AddRectFilledMultiColor(a,b,
            opacity(IM_COL32_BLACK,150.f/255.f*alpha),opacity(IM_COL32_BLACK,150.f/255.f*alpha),
            opacity(color,std::max(0.f,alpha-.4f)),opacity(color,std::max(0.f,alpha-.4f)));
        const ImU32 outline=ImGui::ColorConvertFloat4ToU32({cfg.esp_outline_color[0],cfg.esp_outline_color[1],cfg.esp_outline_color[2],cfg.esp_outline_color[3]*alpha});
        if(cfg.esp_box_style==1) {
            const float width=b.x-a.x,height=b.y-a.y;
            if(width>2.f && height>2.f) {
                const float arm=std::min(std::min(width,height)*.25f,std::min(width,height)*.5f);
                const auto corner=[&](float x,float y,float dx,float dy) {
                    const ImVec2 p{x,y},h{x+dx*arm,y},v{x,y+dy*arm};
                    dl->AddLine(p,h,outline,thickness+2.f);
                    dl->AddLine(p,v,outline,thickness+2.f);
                    dl->AddLine(p,h,color,thickness);
                    dl->AddLine(p,v,color,thickness);
                };
                corner(a.x,a.y, 1.f, 1.f);
                corner(b.x,a.y,-1.f, 1.f);
                corner(a.x,b.y, 1.f,-1.f);
                corner(b.x,b.y,-1.f,-1.f);
            }
        } else {
            dl->AddRect({a.x+.5f,a.y+.5f},{b.x-.5f,b.y-.5f},outline,0,0,thickness);
            dl->AddRect({a.x-.5f,a.y-.5f},{b.x+.5f,b.y+.5f},outline,0,0,thickness);
            dl->AddRect(a,b,color,0,0,thickness);
        }
    }
    if(cfg.esp_head_dot) {
        const float width=b.x-a.x;
        if(width>2.f && b.y>a.y) {
            const float radius=std::clamp(width*.22f,2.f,8.f);
            const ImVec2 center{(a.x+b.x)*.5f,a.y+radius*.6f};
            dl->AddCircleFilled(center,radius+1.5f,opacity(IM_COL32_BLACK,(120.f/255.f)*alpha),16);
            dl->AddCircleFilled(center,radius,color,16);
            dl->AddCircleFilled(center,radius*.45f,opacity(IM_COL32_WHITE,(220.f/255.f)*alpha),12);
        }
    }
}
inline void snapline(ImDrawList* dl, ImVec2 target, ImVec2 viewport_min,
                     ImVec2 viewport_max, ImU32 color, const Config& cfg) {
    if (!cfg.esp_snapline || viewport_max.x <= viewport_min.x ||
        viewport_max.y <= viewport_min.y || !std::isfinite(target.x) ||
        !std::isfinite(target.y)) return;
    const int origin = std::clamp(cfg.esp_line_origin, 0, 2);
    const ImVec2 start{
        (viewport_min.x + viewport_max.x) * .5f,
        viewport_min.y + (viewport_max.y - viewport_min.y) * origin * .5f};
    const float alpha = ((color >> IM_COL32_A_SHIFT) & 255) / 255.f;
    if (cfg.esp_line_custom_color) {
        color = ImGui::ColorConvertFloat4ToU32({cfg.esp_line_color[0],
            cfg.esp_line_color[1], cfg.esp_line_color[2], cfg.esp_line_color[3] * alpha});
    }
    const float width = std::clamp(cfg.esp_line_thickness, .5f, 5.f);
    dl->PushClipRect(viewport_min, viewport_max, true);
    dl->AddLine(start, target, color & IM_COL32_A_MASK, width + 2.f);
    dl->AddLine(start, target, color, width);
    dl->PopClipRect();
}
inline void labels(ImDrawList* dl,ImVec2 a,ImVec2 b,ImU32 color,
                   const char* name,float health,float armor,float distance,const Config& cfg,float screen_width,
                   const char* weapon=nullptr,float max_armor=100.f,float screen_height=0.f) {
    const float alpha=((color>>IM_COL32_A_SHIFT)&255)/255.f;
    const ImU32 white=opacity(IM_COL32_WHITE,alpha);
    const ImU32 black=opacity(IM_COL32_BLACK,alpha);
    const float height=b.y-a.y,center=(a.x+b.x)*.5f;
    const float viewport_height = screen_height > 0.f ? screen_height : ImGui::GetIO().DisplaySize.y;
    snapline(dl, {center, a.y}, {0.f, 0.f}, {screen_width, viewport_height}, color, cfg);
    if(cfg.esp_hpbar && std::isfinite(health) && health>=0.f) {
        const float hp=std::clamp(health,0.f,100.f),f=hp/100.f;
        const float y=b.y-height*f;
        const float offset=(-1.5f+(cfg.esp_thickness-1.f)/10.f)*.5f;
        const float x=a.x-5.f-offset-.7f;
        const ImU32 fill=IM_COL32(int(255*(1-f)),int(255*f),0,int(255*alpha));
        dl->AddRectFilled({x-1.f,a.y-1.f},{x+3.f,b.y+1.f},black);
        if(hp>0.f) {
            // ImGui upstream has no AddShadowRect: layered alpha recreates its soft glow.
            for(int i=6;i>0;--i) dl->AddRectFilled({x-i*.65f,y-i*.35f},{x+2.f+i*.65f,b.y+i*.35f},opacity(fill,alpha*.025f),2.f);
            dl->AddRectFilled({x,y},{x+2.f,b.y},fill);
        }
        if(hp<100.f) {
            char buf[16]; std::snprintf(buf,sizeof(buf),"%.0f",hp);
            auto* font=pixel_font(); const float size=std::clamp((b.x-a.x)/8.f+7.f,9.f,17.f);
            const ImVec2 ts=font->CalcTextSizeA(size,FLT_MAX,0,buf);
            text(dl,font,size,{x+1.f-ts.x*.5f,y-ts.y*.5f},white,buf);
        }
    }
    if(cfg.esp_armor && std::isfinite(armor) && armor>=0.f &&
       std::isfinite(max_armor) && max_armor>0.f) {
        const float f=std::clamp(armor/max_armor,0.f,1.f);
        dl->AddRectFilled({b.x+3.f,a.y-1.f},{b.x+7.f,b.y+1.f},black);
        dl->AddRectFilled({b.x+4.f,b.y-height*f},{b.x+6.f,b.y},opacity(IM_COL32(100,175,255,255),alpha));
    }
    auto* font=esp_font(); const float size=font->FontSize;
    if(cfg.esp_name && name && *name) {
        const ImVec2 ts=font->CalcTextSizeA(size,FLT_MAX,0,name);
        text(dl,font,size,{center-ts.x*.5f,a.y-ts.y-1.1f-cfg.esp_thickness*.05f},white,name);
    }
    float below = b.y + 3.f;
    if(cfg.esp_weapon && weapon && *weapon) {
        const ImVec2 ts=font->CalcTextSizeA(size,FLT_MAX,0,weapon);
        text(dl,font,size,{center-ts.x*.5f,below},white,weapon);
        below += ts.y + 1.f;
    }
    if(cfg.esp_distance && std::isfinite(distance) && distance>=0.f) {
        char buf[32]; std::snprintf(buf,sizeof(buf),"[%.0fm]",distance);
        const ImVec2 ts=font->CalcTextSizeA(size,FLT_MAX,0,buf);
        text(dl,font,size,{center-ts.x*.5f,below},white,buf);
    }
}
}
