#define IMGUI_DEFINE_MATH_OPERATORS
#include "visuals/ui/plutonium_ui.hpp"
#include "imgui_internal.h"
#include "third_party/plutonium/fonts.hpp"
#include "visuals/ui/skeet_assets.hpp"
#include "visuals/ui/skeet_background.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>

namespace so2::plutonium {
namespace {
ImFont *regular=nullptr, *bold=nullptr, *tab_icons=nullptr, *esp=nullptr, *pixel=nullptr;
float scale=1.f;
ImVec4 accent{141.f/255.f,188.f/255.f,0.f,1.f};
float content_x=0.f, content_y=0.f, column_width=0.f, content_height=0.f;
bool split_left=false;
int current_child=0;
int current_page=0;
ImVec2 menu_pos{};
struct PanelState { float height=0.f; bool automatic=true; };
std::unordered_map<std::string,PanelState> panel_states;

float s(float value) { return value*scale; }
ImU32 gray(int value,int alpha=255) { return IM_COL32(value,value,value,alpha); }
ImU32 tint(float alpha=1.f) { return ImGui::GetColorU32(ImVec4(accent.x,accent.y,accent.z,alpha)); }

struct Page { int id; const char* name; };
struct Group { const char* name; const char* icon; const Page* pages; int count; };
constexpr Page combat[]={{0,"Aimbot"},{13,"Hits"}};
constexpr Page visuals[]={{2,"ESP"},{3,"Chams"},{4,"Radar"}};
// Temporarily expose movement controls without the disabled anti-aim page.
constexpr Page movement[]={{11,"Bunnyhop"}};
constexpr Page world[]={{5,"Camera"},{6,"World"}};
constexpr Page config[]={{10,"Config"}};
constexpr Group groups[]={
    {"Combat","C",combat,2}, {"Visuals","B",visuals,3},
    {"Movement","D",movement,1}, {"World","E",world,2},
    {"Config","F",config,1}
};
constexpr const char* panel_names[][3]={
    {"Main","Secondary","Miscellaneous"}, {"General","","Selection"},
    {"General","","Colors"}, {"General","","Visibility"},
    {"General","","Settings"}, {"General","","Status"}, {"General","","Assets"},
    {"","",""}, {"","",""}, {"","",""}, {"General","","System"},
    {"General","","Status"}, {"General","","Pitch"}, {"General","","Events"}
};

int group_for_page(int page) {
    for(int i=0;i<IM_ARRAYSIZE(groups);++i)
        for(int j=0;j<groups[i].count;++j)
            if(groups[i].pages[j].id==page) return i;
    return -1;
}

PanelState& panel_state(int index) {
    const char* title=panel_names[current_page][index];
    const std::string key=title && *title ? title :
        std::to_string(current_page)+"."+std::to_string(index);
    return panel_states[key];
}
float panel_height(int index) {
    const float automatic=split_left && index<2 ?
        (content_height-s(10))*.5f : content_height;
    const PanelState& state=panel_state(index);
    return state.automatic ? automatic : std::max(s(70),state.height);
}
ImVec2 panel_position(int index) {
    return {content_x+(index==2 ? column_width+s(10) : 0.f),
            content_y+(index==1 ? panel_height(0)+s(10) : 0.f)};
}
void draw_panel(int index) {
    const ImVec2 local=panel_position(index);
    const ImVec2 p=menu_pos+local;
    PanelState& state=panel_state(index);
    const ImVec2 grip_min=p+ImVec2(column_width-s(8),panel_height(index)-s(8));
    const ImVec2 grip_max=grip_min+ImVec2(s(6),s(6));
    ImGui::PushID(index);
    const ImGuiID grip_id=ImGui::GetID("##panel_resize");
    const bool grip_hovered=ImGui::IsMouseHoveringRect(grip_min,grip_max,false) &&
        ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows);
    if(grip_hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        state.height=panel_height(index);
        state.automatic=false;
        ImGui::SetActiveID(grip_id,ImGui::GetCurrentWindow());
    }
    bool grip_active=ImGui::GetCurrentContext()->ActiveId==grip_id;
    if(grip_active && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        state.height=std::max(s(70),ImGui::GetMousePos().y-p.y);
    } else if(grip_active) {
        ImGui::ClearActiveID();
        grip_active=false;
    }
    if(grip_hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right))
        ImGui::OpenPopup("##panel_size_popup");
    ImGui::PushStyleColor(ImGuiCol_PopupBg,ImVec4(34/255.f,33/255.f,34/255.f,1));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{s(3),s(6)});
    ImGui::SetNextWindowSize({s(110),s(25)},ImGuiCond_Appearing);
    if(ImGui::BeginPopup("##panel_size_popup",ImGuiWindowFlags_NoDecoration|
                         ImGuiWindowFlags_NoMove)) {
        if(ImGui::Selectable("Calculate height",state.automatic)) {
            if(state.automatic) state.height=panel_height(index);
            state.automatic=!state.automatic;
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar(); ImGui::PopStyleColor();
    ImGui::PopID();
    const ImVec2 q=p+ImVec2(column_width,panel_height(index));
    auto* dl=ImGui::GetWindowDrawList();
    dl->AddRectFilled(p,q,gray(23));
    dl->AddRect(p,q,gray(0,110));
    dl->AddRect(p+ImVec2(1,1),q-ImVec2(1,1),gray(255,26));
    const char* name=panel_names[current_page][index];
    if(name && *name) {
        const ImVec2 text_size=bold ? bold->CalcTextSizeA(s(12),FLT_MAX,0.f,name) : ImGui::CalcTextSize(name);
        dl->AddLine({p.x+s(8),p.y},{p.x+s(16)+text_size.x,p.y},gray(23),s(2));
        dl->AddText(bold ? bold : ImGui::GetFont(),s(12),p+ImVec2(s(13),-s(4)),gray(0,110),name);
        dl->AddText(bold ? bold : ImGui::GetFont(),s(12),p+ImVec2(s(12),-s(5)),gray(255),name);
    }
    dl->AddTriangleFilled(q-ImVec2(s(8),s(2)),q-ImVec2(s(2),s(8)),
        q-ImVec2(s(2),s(2)),grip_active?tint():gray(53));
}

void begin_content(int index) {
    const ImVec2 local=panel_position(index);
    ImGui::SetCursorPos(local);
    const char* id=index==2 ? "##skeet_right" : index==1 ? "##skeet_lower" : "##skeet_left";
    ImGui::BeginChild(id,{column_width,panel_height(index)},ImGuiChildFlags_None,
                      ImGuiWindowFlags_AlwaysUseWindowPadding);
    current_child=index;
    ImGui::PushItemWidth(-1.f);
}
void finish_content() {
    auto* child=ImGui::GetCurrentWindow();
    const bool scrollable=child->ScrollbarY;
    const float scroll=child->Scroll.y, scroll_max=child->ScrollMax.y;
    const int index=current_child;
    ImGui::PopItemWidth(); ImGui::EndChild();
    if(scrollable) {
        const ImVec2 p=menu_pos+panel_position(index);
        const ImVec2 q=p+ImVec2(column_width,panel_height(index));
        auto* dl=ImGui::GetWindowDrawList();
        if(scroll<scroll_max-s(2))
            ImGui::RenderArrow(dl,{q.x-s(22),q.y-s(12)},gray(255),ImGuiDir_Down,.65f);
        if(scroll>0)
            ImGui::RenderArrow(dl,{q.x-s(22),p.y+s(5)},gray(255),ImGuiDir_Up,.65f);
    }
}
}

void initialize() {
    auto& io=ImGui::GetIO();
    const char* verdana="C:\\Windows\\Fonts\\verdana.ttf";
    const char* verdana_bold="C:\\Windows\\Fonts\\verdanab.ttf";
    FILE* file=std::fopen(verdana,"rb");
    if(file) {
        std::fclose(file);
        ImFontConfig font_cfg;
        font_cfg.PixelSnapH=false; font_cfg.OversampleH=5; font_cfg.OversampleV=5;
        font_cfg.RasterizerMultiply=1.2f;
        regular=io.Fonts->AddFontFromFileTTF(verdana,12.f,&font_cfg,io.Fonts->GetGlyphRangesCyrillic());
    }
    file=std::fopen(verdana_bold,"rb");
    if(file) {
        std::fclose(file);
        ImFontConfig font_cfg;
        font_cfg.PixelSnapH=false; font_cfg.OversampleH=5; font_cfg.OversampleV=5;
        font_cfg.RasterizerMultiply=1.2f;
        bold=io.Fonts->AddFontFromFileTTF(verdana_bold,12.f,&font_cfg,io.Fonts->GetGlyphRangesCyrillic());
    }
    ImFontConfig cfg; cfg.FontDataOwnedByAtlas=false;
    if(!regular) regular=io.Fonts->AddFontFromMemoryTTF(plutonium_assets::montserrat_med,
        sizeof(plutonium_assets::montserrat_med),12.f,&cfg,io.Fonts->GetGlyphRangesCyrillic());
    if(!bold) bold=regular;
    static const ImWchar tab_range[]={0x42,0x49,0};
    tab_icons=io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(skeet_assets::icons_ttf),
        sizeof(skeet_assets::icons_ttf),37.f,&cfg,tab_range);
    pixel=io.Fonts->AddFontFromMemoryTTF(plutonium_assets::font_pixel,
        sizeof(plutonium_assets::font_pixel),10.f,&cfg);
    const char* tahoma="C:\\Windows\\Fonts\\tahoma.ttf";
    file=std::fopen(tahoma,"rb");
    if(file) { std::fclose(file); esp=io.Fonts->AddFontFromFileTTF(tahoma,13.f,nullptr,io.Fonts->GetGlyphRangesCyrillic()); }
    if(!regular) regular=io.Fonts->AddFontDefault();
    if(!esp) esp=regular;
    if(!pixel) pixel=esp;
    io.FontDefault=regular;
    io.ConfigWindowsMoveFromTitleBarOnly=false;
}
ImFont* esp_font() { return esp ? esp : ImGui::GetFont(); }
ImFont* pixel_font() { return pixel ? pixel : ImGui::GetFont(); }

void apply_theme(const float* color) {
    accent={color[0],color[1],color[2],1.f};
    auto& st=ImGui::GetStyle();
    st.WindowRounding=0.f; st.ChildRounding=0.f; st.FrameRounding=0.f;
    st.PopupRounding=0.f; st.WindowBorderSize=1.f; st.ChildBorderSize=1.f;
    st.FrameBorderSize=1.f; st.ScrollbarSize=8.f; st.ScrollbarRounding=0.f;
    st.WindowPadding={0,0}; st.ItemSpacing={8.f,4.f}; st.FramePadding={4.f,3.f};
    st.GrabRounding=0.f;
    auto* c=st.Colors;
    c[ImGuiCol_Text]={1,1,1,1}; c[ImGuiCol_TextDisabled]={.5f,.5f,.5f,1};
    c[ImGuiCol_WindowBg]={34/255.f,34/255.f,34/255.f,1};
    c[ImGuiCol_ChildBg]={0,0,0,0}; c[ImGuiCol_PopupBg]={35/255.f,35/255.f,35/255.f,1};
    c[ImGuiCol_Border]={0,0,0,1}; c[ImGuiCol_BorderShadow]={0,0,0,0};
    c[ImGuiCol_FrameBg]={32/255.f,32/255.f,32/255.f,1};
    c[ImGuiCol_FrameBgHovered]={40/255.f,40/255.f,40/255.f,1};
    c[ImGuiCol_FrameBgActive]={47/255.f,47/255.f,47/255.f,1};
    c[ImGuiCol_Button]=c[ImGuiCol_FrameBg]; c[ImGuiCol_ButtonHovered]=c[ImGuiCol_FrameBgHovered];
    c[ImGuiCol_ButtonActive]=c[ImGuiCol_FrameBgActive];
    c[ImGuiCol_Header]={accent.x,accent.y,accent.z,.16f};
    c[ImGuiCol_HeaderHovered]={accent.x,accent.y,accent.z,.28f};
    c[ImGuiCol_HeaderActive]={accent.x,accent.y,accent.z,.38f};
    c[ImGuiCol_CheckMark]=c[ImGuiCol_SliderGrab]=c[ImGuiCol_SliderGrabActive]=accent;
    c[ImGuiCol_ScrollbarBg]={.055f,.055f,.055f,1};
    c[ImGuiCol_ScrollbarGrab]={.25f,.25f,.25f,1};
    c[ImGuiCol_ScrollbarGrabHovered]=c[ImGuiCol_ScrollbarGrabActive]=accent;
    c[ImGuiCol_Separator]={.17f,.17f,.17f,1};
    c[ImGuiCol_TextSelectedBg]={accent.x,accent.y,accent.z,.35f};
    c[ImGuiCol_Tab]={.09f,.09f,.09f,1};
    c[ImGuiCol_TabHovered]={accent.x,accent.y,accent.z,.23f};
    c[ImGuiCol_TabSelected]={accent.x,accent.y,accent.z,.3f};
}

bool begin(bool* open,int& page,const float* color) {
    apply_theme(color);
    const ImVec2 screen=ImGui::GetIO().DisplaySize;
    scale=std::clamp(std::min((screen.x-24.f)/867.f,(screen.y-24.f)/555.f),.45f,1.f);
    const ImVec2 initial(s(867),s(555));
    ImGui::SetNextWindowSize(initial,ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos((screen-initial)*.5f,ImGuiCond_FirstUseEver);
    if(auto* old=ImGui::FindWindowByName("##PlutoniumSO2")) {
        ImVec2 p=old->Pos;
        p.x=std::clamp(p.x,0.f,std::max(0.f,screen.x-old->Size.x));
        p.y=std::clamp(p.y,0.f,std::max(0.f,screen.y-old->Size.y));
        ImGui::SetNextWindowPos(p);
    }
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{0,0});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize,{s(500),s(450)});
    if(!ImGui::Begin("##PlutoniumSO2",open,ImGuiWindowFlags_NoTitleBar|
                    ImGuiWindowFlags_NoScrollbar|ImGuiWindowFlags_NoCollapse|
                    ImGuiWindowFlags_NoScrollWithMouse)) {
        ImGui::End(); ImGui::PopStyleVar(2); return false;
    }
    menu_pos=ImGui::GetWindowPos();
    const ImVec2 size=ImGui::GetWindowSize();
    ImGui::SetWindowFontScale(scale);
    auto* dl=ImGui::GetWindowDrawList();
    const ImVec2 p=menu_pos,q=p+size;
    dl->AddRect(p+ImVec2(s(1),s(1)),q-ImVec2(s(1),s(1)),gray(255,26));
    dl->AddRectFilled(p+ImVec2(s(2),s(2)),q-ImVec2(s(2),s(2)),gray(34));
    if(auto texture=skeet_background::texture())
        dl->AddImage(texture,p+ImVec2(s(5),s(5)),q-ImVec2(s(5),s(5)));
    else {
        dl->AddRectFilled(p+ImVec2(s(5),s(5)),q-ImVec2(s(5),s(5)),gray(12));
        for(float x=s(7);x<size.x-s(5);x+=s(4))
            dl->AddLine(p+ImVec2(x,s(6)),p+ImVec2(x,size.y-s(6)),gray(255,2));
    }
    dl->AddRect(p+ImVec2(s(5),s(5)),q-ImVec2(s(5),s(5)),gray(255,26));
    dl->AddRectFilled(p+ImVec2(s(6),s(6)),p+ImVec2(s(75),s(21)),gray(12));
    dl->AddRectFilled(p+ImVec2(s(6),s(429)),p+ImVec2(s(75),size.y-s(6)),gray(12));
    dl->AddLine(p+ImVec2(s(75),s(8)),p+ImVec2(s(75),s(21)),gray(255,13));
    dl->AddLine(p+ImVec2(s(74),s(8)),p+ImVec2(s(74),s(21)),gray(0));
    dl->AddLine(p+ImVec2(s(75),s(429)),p+ImVec2(s(75),size.y-s(6)),gray(255,13));
    dl->AddLine(p+ImVec2(s(74),s(429)),p+ImVec2(s(74),size.y-s(6)),gray(0));
    // Three layered strokes reproduce the archived blue/magenta/lime border.
    const float middle=size.x*.5f;
    dl->AddRectFilled(p+ImVec2(s(6),s(7)),p+ImVec2(middle-s(6),s(9)),gray(12));
    dl->AddRectFilled(p+ImVec2(middle+s(6),s(7)),p+ImVec2(size.x-s(7),s(9)),gray(12));
    dl->AddRectFilledMultiColor(p+ImVec2(s(7),s(8)),p+ImVec2(middle+s(6),s(10)),
        IM_COL32(55,177,218,255),IM_COL32(201,84,192,255),
        IM_COL32(201,84,192,255),IM_COL32(55,177,218,255));
    dl->AddRectFilledMultiColor(p+ImVec2(middle+s(6),s(8)),p+ImVec2(size.x-s(7),s(10)),
        IM_COL32(201,84,192,255),IM_COL32(204,227,54,255),
        IM_COL32(204,227,54,255),IM_COL32(201,84,192,255));
    dl->AddRectFilled(p+ImVec2(s(7),s(9)),p+ImVec2(size.x-s(7),s(11)),IM_COL32(0,0,0,110));

    int selected=group_for_page(page);
    if(selected<0) { page=0; selected=0; }
    for(int n=0;n<IM_ARRAYSIZE(groups);++n) {
        const ImVec2 tab=p+ImVec2(s(6),s(21+68*n));
        ImGui::SetCursorPos({s(6),s(21+68*n)});
        ImGui::PushID(n);
        if(ImGui::InvisibleButton("##tab",{s(68),s(68)})) {
            if(selected==n && groups[n].count>1) {
                int current=0;
                for(int j=0;j<groups[n].count;++j)
                    if(groups[n].pages[j].id==page) current=j;
                page=groups[n].pages[(current+1)%groups[n].count].id;
            } else page=groups[n].pages[0].id;
            selected=n;
        }
        const bool hovered=ImGui::IsItemHovered();
        if(hovered) {
            const Group& group=groups[n];
            if(group.count>1) {
                int active=0;
                for(int j=0;j<group.count;++j)
                    if(group.pages[j].id==page) { active=j; break; }
                ImGui::SetTooltip("%s / %s (%d/%d). Нажми ещё раз для смены раздела.",
                    group.name,group.pages[active].name,active+1,group.count);
            }
            else ImGui::SetTooltip("%s",group.name);
            if(group.count>1 && ImGui::IsMouseClicked(ImGuiMouseButton_Right))
                ImGui::OpenPopup("##section_pages");
        }
        if(ImGui::BeginPopup("##section_pages")) {
            for(int j=0;j<groups[n].count;++j)
                if(ImGui::Selectable(groups[n].pages[j].name,groups[n].pages[j].id==page)) {
                    page=groups[n].pages[j].id;
                    selected=n;
                }
            ImGui::EndPopup();
        }
        if(n!=selected) {
            dl->AddRectFilled(tab,tab+ImVec2(s(68),s(68)),gray(12));
            dl->AddLine(tab+ImVec2(s(68),0),tab+ImVec2(s(68),s(68)),gray(0));
            dl->AddLine(tab+ImVec2(s(69),0),tab+ImVec2(s(69),s(68)),gray(255,13));
        } else {
            dl->AddLine(tab,tab+ImVec2(s(69),0),gray(0));
            dl->AddLine(tab+ImVec2(0,s(1)),tab+ImVec2(s(69),s(1)),gray(255,14));
            dl->AddLine(tab+ImVec2(0,s(67)),tab+ImVec2(s(69),s(67)),gray(0));
        }
        if(tab_icons) {
            const char* glyph=groups[n].icon;
            const ImVec2 glyph_size=tab_icons->CalcTextSizeA(s(37),FLT_MAX,0.f,glyph);
            dl->AddText(tab_icons,s(37),tab+ImVec2((s(68)-glyph_size.x)*.5f,
                (s(68)-glyph_size.y)*.5f),gray(n==selected?230:hovered?128:64),glyph);
        }
        ImGui::PopID();
    }
    current_page=page;
    content_x=s(90); content_y=s(25);
    content_height=size.y-s(48);
    split_left=page==0;
    column_width=(size.x-s(105)-s(10))*.5f;
    draw_panel(0);
    if(split_left) draw_panel(1);
    draw_panel(2);
    ImGui::PushID(page);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,{s(8),s(8)});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{s(17),s(14)});
    begin_content(0);
    return true;
}
void next_group() {
    if(!split_left || current_child!=0) return;
    finish_content();
    begin_content(1);
}
void next_column() {
    if(current_child==2) return;
    finish_content();
    begin_content(2);
}
void end() {
    finish_content();
    ImGui::PopStyleVar(2); ImGui::PopID();
    ImGui::End(); ImGui::PopStyleVar(2);
}

bool toggle(const char* label,bool* value) {
    auto* window=ImGui::GetCurrentWindow();
    if(window->SkipItems) return false;
    const ImVec2 p=ImGui::GetCursorScreenPos();
    const char* label_end=ImGui::FindRenderedTextEnd(label);
    const ImVec2 label_size=ImGui::CalcTextSize(label,label_end);
    const ImRect box(p,p+ImVec2(s(9),s(9)));
    const ImRect total(p,p+ImVec2(s(19)+label_size.x,s(9)));
    const ImGuiID id=window->GetID(label);
    ImGui::ItemSize(total,ImGui::GetStyle().FramePadding.y);
    if(!ImGui::ItemAdd(total,id,&box)) return false;
    bool hover=false,held=false;
    const bool pressed=ImGui::ButtonBehavior(total,id,&hover,&held);
    if(pressed) { *value=!*value; ImGui::MarkItemEdited(id); }
    auto* dl=window->DrawList;
    const ImVec2 b=p+ImVec2(s(9),s(9));
    const float alpha=ImGui::GetStyle().Alpha;
    if(*value)
        dl->AddRectFilledMultiColor(p,b,tint(alpha),tint(alpha),tint(.6f*alpha),tint(.6f*alpha));
    else
        dl->AddRectFilledMultiColor(p,b,gray(hover?91:76,int(255*alpha)),
            gray(hover?91:76,int(255*alpha)),gray(hover?66:51,int(255*alpha)),
            gray(hover?66:51,int(255*alpha)));
    dl->AddRect(p,b,gray(0,int(255*alpha)));
    dl->AddText(p+ImVec2(s(20),(s(9)-ImGui::GetFontSize())*.5f),
                ImGui::GetColorU32(ImGuiCol_Text),label,label_end);
    return pressed;
}

static bool slider(const char* label,ImGuiDataType type,void* value,const void* lo,const void* hi,const char* format) {
    auto* window=ImGui::GetCurrentWindow();
    if(window->SkipItems) return false;
    auto& context=*ImGui::GetCurrentContext();
    const ImGuiID id=window->GetID(label);
    const ImVec2 p=ImGui::GetCursorScreenPos();
    const float label_height=ImGui::CalcTextSize(label).y;
    const float width=ImGui::GetWindowWidth()-s(70);
    const ImRect rect(p,p+ImVec2(width,label_height+s(10)));
    const ImRect track(p+ImVec2(s(20),label_height+s(4)),
                       p+ImVec2(std::max(s(30),width),label_height+s(10)));
    ImGui::ItemSize(rect);
    if(!ImGui::ItemAdd(rect,id,&track,ImGuiItemFlags_Inputable)) return false;
    const bool hovered=ImGui::ItemHoverable(track,id,context.LastItemData.ItemFlags);
    const bool clicked=hovered && ImGui::IsMouseClicked(0);
    const bool active=clicked || context.NavActivateId==id;
    if(ImGui::TempInputIsActive(id) || (clicked && context.IO.KeyCtrl))
        return ImGui::TempInputScalar(rect,id,label,type,value,format,lo,hi);
    if(active) {
        ImGui::SetActiveID(id,window); ImGui::SetFocusID(id,window); ImGui::FocusWindow(window);
        if(clicked) ImGui::SetKeyOwner(ImGuiKey_MouseLeft,id);
        context.ActiveIdUsingNavDirMask|=(1<<ImGuiDir_Left)|(1<<ImGuiDir_Right);
    }
    ImRect grab;
    const bool changed=ImGui::SliderBehavior(track,id,type,value,lo,hi,format,
        ImGuiSliderFlags_AlwaysClamp,&grab);
    if(changed) ImGui::MarkItemEdited(id);
    auto* dl=window->DrawList;
    const float cx=std::clamp(grab.GetCenter().x,track.Min.x,track.Max.x);
    const float alpha=ImGui::GetStyle().Alpha;
    dl->AddRectFilledMultiColor(track.Min,track.Max,
        gray(hovered?91:76,int(255*alpha)),gray(hovered?91:76,int(255*alpha)),
        gray(hovered?66:51,int(255*alpha)),gray(hovered?66:51,int(255*alpha)));
    dl->AddRectFilledMultiColor(track.Min,{grab.Max.x+s(1),track.Max.y},
        tint(alpha),tint(alpha),tint(.6f*alpha),tint(.6f*alpha));
    dl->AddRect(track.Min,track.Max,gray(0));
    char buf[64]; ImGui::DataTypeFormatString(buf,sizeof(buf),type,value,format);
    const char* label_end=ImGui::FindRenderedTextEnd(label);
    dl->AddText(p+ImVec2(s(20),0),ImGui::GetColorU32(ImGuiCol_Text),label,label_end);
    const ImVec2 value_at=grab.Max-ImVec2(s(6),s(4));
    for(int x=-1;x<=1;++x) for(int y=-1;y<=1;++y)
        dl->AddText(bold?bold:ImGui::GetFont(),s(12),
            value_at+ImVec2(s(float(x)),s(float(y))),gray(0,128),buf);
    dl->AddText(bold?bold:ImGui::GetFont(),s(12),value_at,
                ImGui::GetColorU32(ImGuiCol_Text),buf);
    if(hovered && ImGui::CalcTextSize(label).x>rect.GetWidth()-s(60))
        ImGui::SetTooltip("%.*s",int(label_end-label),label);
    return changed;
}
bool slider_float(const char* label,float* value,float lo,float hi,const char* format) {
    return slider(label,ImGuiDataType_Float,value,&lo,&hi,format);
}
bool slider_int(const char* label,int* value,int lo,int hi,const char* format) {
    return slider(label,ImGuiDataType_S32,value,&lo,&hi,format);
}
bool input_int(const char* label,int* value,int lo,int hi) {
    ImGui::PushID(label); ImGui::TextUnformatted(label); ImGui::SetNextItemWidth(-1.f);
    const bool changed=ImGui::InputInt("##value",value,0,0);
    if(changed) *value=std::clamp(*value,lo,hi);
    ImGui::PopID(); return changed;
}
bool begin_combo(const char* label,const char* preview) {
    auto* window=ImGui::GetCurrentWindow();
    if(window->SkipItems) return false;
    const ImVec2 p=ImGui::GetCursorScreenPos();
    const char* label_end=ImGui::FindRenderedTextEnd(label);
    const float label_height=ImGui::GetFontSize();
    const float width=ImGui::GetWindowWidth()-s(70);
    const ImVec2 field_min=p+ImVec2(s(20),label_height+s(4));
    const ImVec2 field_max=p+ImVec2(std::max(s(30),width),label_height+s(25));
    const ImRect field(field_min,field_max);
    const ImRect total(p,field_max);
    const ImGuiID id=window->GetID(label);
    ImGui::ItemSize(total,ImGui::GetStyle().FramePadding.y);
    if(!ImGui::ItemAdd(total,id,&field)) return false;
    bool hover=false,held=false;
    const bool pressed=ImGui::ButtonBehavior(field,id,&hover,&held);
    if(pressed) ImGui::OpenPopup(label);
    const bool popup_open=ImGui::IsPopupOpen(label);
    auto* dl=ImGui::GetWindowDrawList();
    const bool highlighted=hover || popup_open;
    dl->AddRectFilledMultiColor(field_min,field_max,
        gray(highlighted?41:31),gray(highlighted?41:31),
        gray(highlighted?46:36),gray(highlighted?46:36));
    dl->AddRect(field_min,field_max,gray(0));
    if(label_end!=label) dl->AddText({field_min.x,p.y},ImGui::GetColorU32(ImGuiCol_Text),label,label_end);
    if(preview) {
        dl->PushClipRect(field_min+ImVec2(s(9),0),field_max-ImVec2(s(16),0),true);
        dl->AddText(field_min+ImVec2(s(9),s(4)),gray(163),preview);
        dl->PopClipRect();
    }
    const ImVec2 arrow=field_max-ImVec2(s(14),s(14));
    dl->AddTriangleFilled(arrow,arrow+ImVec2(s(8),0),
        arrow+ImVec2(s(4),s(5)),gray(166));
    ImGui::SetNextWindowPos({field_min.x,field_max.y+s(3)},ImGuiCond_Appearing);
    ImGui::SetNextWindowSizeConstraints({field_max.x-field_min.x,0},
        {field_max.x-field_min.x,s(200)});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{s(3),s(4)});
    ImGui::PushStyleColor(ImGuiCol_PopupBg,ImVec4(35/255.f,35/255.f,35/255.f,1.f));
    const bool result=ImGui::BeginPopup(label,ImGuiWindowFlags_NoMove);
    ImGui::PopStyleColor(); ImGui::PopStyleVar();
    return result;
}
void end_combo() { ImGui::EndPopup(); }
bool combo(const char* label,int* value,const char* const* names,int count) {
    const char* preview=(*value>=0 && *value<count) ? names[*value] : "";
    bool changed=false;
    if(begin_combo(label,preview)) {
        for(int n=0;n<count;++n)
            if(ImGui::Selectable(names[n],n==*value)) { *value=n; changed=true; }
        end_combo();
    }
    return changed;
}
bool combo(const char* label,int* value,const char* names) {
    const char* preview="";
    int count=0;
    for(const char* item=names;*item;item+=std::strlen(item)+1,++count)
        if(count==*value) preview=item;
    bool changed=false;
    if(begin_combo(label,preview)) {
        int index=0;
        for(const char* item=names;*item;item+=std::strlen(item)+1,++index)
            if(ImGui::Selectable(item,index==*value)) { *value=index; changed=true; }
        end_combo();
    }
    return changed;
}
bool button(const char* label,ImVec2 size) {
    auto* window=ImGui::GetCurrentWindow();
    if(window->SkipItems) return false;
    const char* label_end=ImGui::FindRenderedTextEnd(label);
    const ImVec2 text_size=ImGui::CalcTextSize(label);
    if(size.x<=0.f) size.x=text_size.x+s(8);
    if(size.y<=0.f) size.y=text_size.y+s(6);
    const ImVec2 p=window->DC.CursorPos+ImVec2(s(20),0);
    const ImRect bb(p,p+size);
    const ImGuiID id=window->GetID(label);
    ImGui::ItemSize(size,ImGui::GetStyle().FramePadding.y);
    if(!ImGui::ItemAdd(bb,id)) return false;
    bool hovered=false,held=false;
    const bool pressed=ImGui::ButtonBehavior(bb,id,&hovered,&held);
    const int top=held?26:hovered?40:34;
    const int bottom=held?34:hovered?32:26;
    auto* dl=ImGui::GetWindowDrawList();
    dl->AddRectFilledMultiColor(p,p+size,gray(top),gray(top),gray(bottom),gray(bottom));
    dl->AddRect(p,p+size,gray(0));
    dl->AddRect(p+ImVec2(1,1),p+size-ImVec2(1,1),gray(255,26));
    const ImVec2 text_at=p+(size-text_size)*.5f;
    dl->AddText(text_at+ImVec2(1,1),gray(0,110),label,label_end);
    dl->AddText(text_at,ImGui::GetColorU32(ImGuiCol_Text),label,label_end);
    return pressed;
}
bool color_edit(const char* label,float* color,bool alpha) {
    ImGui::PushID(label); ImGui::TextUnformatted(label);
    ImGui::SameLine();
    const auto flags=ImGuiColorEditFlags_NoInputs|ImGuiColorEditFlags_NoLabel|
        ImGuiColorEditFlags_NoOptions|ImGuiColorEditFlags_AlphaBar;
    const bool changed=alpha ? ImGui::ColorEdit4("##color",color,flags) :
                                ImGui::ColorEdit3("##color",color,flags);
    ImGui::PopID(); return changed;
}
}
