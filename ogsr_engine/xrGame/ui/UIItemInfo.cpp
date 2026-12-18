#include "stdafx.h"

#include "uiiteminfo.h"
#include "uistatic.h"
#include "UIXmlInit.h"

#include "UIListWnd.h"
#include "UIProgressBar.h"
#include "UIScrollView.h"

#include "../string_table.h"
#include "../Inventory_Item.h"
#include "UIInventoryUtilities.h"
#include "../PhysicsShellHolder.h"
#include "UIWpnParams.h"
#include "ui_af_params.h"
#include "UICellItem.h"
#include "UICellItemFactory.h"
#include <format>
#include "UIFrameWindow.h"
#include "UIDragDropListEx.h"
#include "../UICursor.h"

CUIItemInfo::CUIItemInfo()
{
    UIItemImageSize.set(0.0f, 0.0f);
    UICondProgresBar = NULL;
    UICondition = NULL;
    UICost = NULL;
    UIWeight = NULL;
    UIItemImage = NULL;
    UIDesc = NULL;
    UIWpnParams = NULL;
    UIArtefactParams = NULL;
    UIName = NULL;
    m_pInvItem = NULL;
    m_b_force_drawing = false;
}

CUIItemInfo::~CUIItemInfo()
{
    xr_delete(UIWpnParams);
    xr_delete(UIArtefactParams);
}

void CUIItemInfo::Init(LPCSTR xml_name)
{
    CUIXml uiXml;
    bool xml_result = uiXml.Init(CONFIG_PATH, UI_PATH, xml_name);
    R_ASSERT2(xml_result, "xml file not found");

    CUIXmlInit xml_init;

    if (uiXml.NavigateToNode("main_frame", 0))
    {
        Frect wnd_rect;
        wnd_rect.x1 = uiXml.ReadAttribFlt("main_frame", 0, "x", 0);
        wnd_rect.y1 = uiXml.ReadAttribFlt("main_frame", 0, "y", 0);

        wnd_rect.x2 = uiXml.ReadAttribFlt("main_frame", 0, "width", 0);
        wnd_rect.y2 = uiXml.ReadAttribFlt("main_frame", 0, "height", 0);

        inherited::Init(wnd_rect.x1, wnd_rect.y1, wnd_rect.x2, wnd_rect.y2);
    }

    if (uiXml.NavigateToNode("static_name", 0))
    {
        UIName = xr_new<CUIStatic>();
        AttachChild(UIName);
        UIName->SetAutoDelete(true);
        xml_init.InitStatic(uiXml, "static_name", 0, UIName);
    }
    if (uiXml.NavigateToNode("static_weight", 0))
    {
        UIWeight = xr_new<CUIStatic>();
        AttachChild(UIWeight);
        UIWeight->SetAutoDelete(true);
        xml_init.InitStatic(uiXml, "static_weight", 0, UIWeight);
    }

    if (uiXml.NavigateToNode("static_cost", 0))
    {
        UICost = xr_new<CUIStatic>();
        AttachChild(UICost);
        UICost->SetAutoDelete(true);
        xml_init.InitStatic(uiXml, "static_cost", 0, UICost);
    }

    if (uiXml.NavigateToNode("static_condition", 0))
    {
        UICondition = xr_new<CUIStatic>();
        AttachChild(UICondition);
        UICondition->SetAutoDelete(true);
        xml_init.InitStatic(uiXml, "static_condition", 0, UICondition);
    }

    if (uiXml.NavigateToNode("condition_progress", 0))
    {
        UICondProgresBar = xr_new<CUIProgressBar>();
        AttachChild(UICondProgresBar);
        UICondProgresBar->SetAutoDelete(true);
        xml_init.InitProgressBar(uiXml, "condition_progress", 0, UICondProgresBar);
    }

    if (uiXml.NavigateToNode("descr_list", 0))
    {
        UIWpnParams = xr_new<CUIWpnParams>();
        UIWpnParams->InitFromXml(uiXml);

        UIArtefactParams = xr_new<CUIArtefactParams>();
        UIArtefactParams->InitFromXml(uiXml);

        UIDesc = xr_new<CUIScrollView>();
        AttachChild(UIDesc);
        UIDesc->SetAutoDelete(true);
        xml_init.InitScrollView(uiXml, "descr_list", 0, UIDesc);

        m_desc_info.bShowDescrText = !!uiXml.ReadAttribInt("descr_list", 0, "only_text_info", 1);
        xml_init.InitFont(uiXml, "descr_list:font", 0, m_desc_info.uDescClr, m_desc_info.pDescFont);
    }

    if (uiXml.NavigateToNode("image_static", 0))
    {
        UIItemImage = xr_new<CUIStatic>();
        AttachChild(UIItemImage);
        UIItemImage->SetAutoDelete(true);
        xml_init.InitStatic(uiXml, "image_static", 0, UIItemImage);
        UIItemImage->TextureAvailable(true);

        UIItemImage->TextureOff();
        UIItemImage->ClipperOn();
        UIItemImageSize.set(UIItemImage->GetWidth(), UIItemImage->GetHeight());
    }

    xml_init.InitAutoStaticGroup(uiXml, "auto", 0, this);
}

void CUIItemInfo::Init(float x, float y, float width, float height, LPCSTR xml_name)
{
    inherited::Init(x, y, width, height);
    Init(xml_name);
}

void CUIItemInfo::InitItem(CInventoryItem* pInvItem)
{
    m_pInvItem = pInvItem;
    // the previous item's icon cell
    if (UIItemImage)
        UIItemImage->DetachAll();
    if (!m_pInvItem)
        return;

    if (UIName)
    {
        UIName->SetText(pInvItem->Name());
    }
    if (UIWeight)
    {
        string256 str;
        sprintf_s(str, "%3.2f kg", pInvItem->Weight());
        UIWeight->SetText(str);
    }
    if (UICost)
    {
        static const char* StMoneyDescr = CStringTable().translate("ui_st_money_descr").c_str();  
        UICost->SetText(std::format("{} {}", pInvItem->Cost(), StMoneyDescr).c_str());
    }

    if (UICondProgresBar)
    {
        float cond = pInvItem->GetConditionToShow();
        UICondProgresBar->Show(true);
        UICondProgresBar->SetProgressPos(cond * 100.0f + 1.0f - EPS);
    }

    if (UIDesc)
    {
        UIDesc->Clear();
        VERIFY(0 == UIDesc->GetSize());
        TryAddWpnInfo(pInvItem->object());
        TryAddArtefactInfo(pInvItem->object().cNameSect());
        TryAddCustomInfo(pInvItem->object());
        if (m_desc_info.bShowDescrText)
        {
            CUIStatic* pItem = xr_new<CUIStatic>();
            pItem->SetTextColor(m_desc_info.uDescClr);
            pItem->SetFont(m_desc_info.pDescFont);
            pItem->SetWidth(UIDesc->GetDesiredChildWidth());
            pItem->SetTextComplexMode(true);
            pItem->SetText(*pInvItem->ItemDescription());
            pItem->AdjustHeightToText();
            UIDesc->AddWindow(pItem, true);
        }
        UIDesc->ScrollToBegin();
    }
    if (UIItemImage)
    {
        // the item's icon is its cell in icon mode (the 3D model or the 2D icon with a weapon's addons, as in the inventory lists): the
        // static takes the icon's inventory size (from its top left corner, as the 2D icon was drawn), smaller to fit in its XML size
        const Frect rect = pInvItem->m_icon_params.original_rect();
        const float w = rect.width() * UI()->get_current_kx(), h = rect.height();
        const float scale = std::min({1.f, UIItemImageSize.x / std::max(w, 1.f), UIItemImageSize.y / std::max(h, 1.f)});
        UIItemImage->TextureOff();
        UIItemImage->ClipperOn();
        UIItemImage->SetWidth(w * scale);
        UIItemImage->SetHeight(h * scale);

        CUICellItem* cell = create_icon_cell_item(pInvItem);
        cell->SetAutoDelete(true);
        cell->SetWindowName(item_icon_cell_name);
        cell->InitIcon(UIItemImage);
    }
}

void CUIItemInfo::TryAddWpnInfo(CPhysicsShellHolder& obj)
{
    if (UIWpnParams->Check(obj))
    {
        UIWpnParams->SetInfo(obj);
        UIDesc->AddWindow(UIWpnParams, false);
    }
}

void CUIItemInfo::TryAddArtefactInfo(const shared_str& af_section)
{
    if (UIArtefactParams->Check(af_section))
    {
        UIArtefactParams->SetInfo(af_section);
        UIDesc->AddWindow(UIArtefactParams, false);
    }
}

#include "script_game_object.h"

void CUIItemInfo::TryAddCustomInfo(CPhysicsShellHolder& obj)
{
    if (pSettings->line_exist("engine_callbacks", "ui_item_info_callback"))
    {
        const char* callback = pSettings->r_string("engine_callbacks", "ui_item_info_callback");
        if (luabind::functor<void> lua_function; ai().script_engine().functor(callback, lua_function))
        {
            lua_function(UIDesc, obj.lua_game_object());
        }
    }
}

void CUIItemInfo::Draw()
{
    if (m_pInvItem || m_b_force_drawing)
        inherited::Draw();
}

// ---------------------------------------------------------------------------------------------------------------------------------
xr_vector<CUIItemHoverInfo*> CUIItemHoverInfo::s_all;

CUIItemHoverInfo::~CUIItemHoverInfo() { std::erase(s_all, this); }

CUIItemHoverInfo* CUIItemHoverInfo::Create(CUIWindow* parent, LPCSTR xml_name)
{
    string_path fn;
    if (!FS.exist(fn, fsgame::game_configs, "ui\\", UI()->get_xml_name(xml_name).c_str()))
        return nullptr;

    CUIXml xml;
    if (!xml.Init(CONFIG_PATH, UI_PATH, xml_name))
        return nullptr;

    auto* hover = xr_new<CUIItemHoverInfo>();
    if (xml.NavigateToNode("background", 0))
    {
        hover->m_back = xr_new<CUIFrameWindow>();
        hover->m_back->SetAutoDelete(true);
        hover->AttachChild(hover->m_back); // first: under the rest
        CUIXmlInit::InitFrameWindow(xml, "background", 0, hover->m_back);
    }
    hover->Init(xml_name);

    hover->m_delay = static_cast<u32>(xml.ReadAttribInt("main_frame", 0, "delay", static_cast<int>(hover->m_delay)));
    hover->m_max_height = xml.ReadAttribFlt("main_frame", 0, "max_height", 0.f);
    hover->m_offset.x = xml.ReadAttribFlt("main_frame", 0, "offset_x", hover->m_offset.x);
    hover->m_offset.y = xml.ReadAttribFlt("main_frame", 0, "offset_y", hover->m_offset.y);
    hover->m_bottom_indent = xml.ReadAttribFlt("main_frame", 0, "bottom_indent", hover->m_bottom_indent);

    hover->SetAutoDelete(true);
    hover->Enable(false); // never takes the mouse
    parent->AttachChild(hover);
    s_all.push_back(hover);
    return hover;
}

void CUIItemHoverInfo::CellFocus(CUICellItem* cell, CInventoryItem* item, bool focus)
{
    if (!cell->OwnerList())
        return;
    CUIWindow* top = cell->OwnerList()->GetTop();
    for (auto* hover : s_all)
    {
        if (hover->GetTop() != top)
            continue;
        if (focus)
        {
            hover->m_cell = cell;
            hover->m_item = item;
            hover->m_focus_time = Device.dwTimeGlobal;
            hover->m_shown = false;
        }
        else if (hover->m_cell == cell)
            hover->Reset();
    }
}

void CUIItemHoverInfo::CellGone(CUICellItem* cell)
{
    for (auto* hover : s_all)
        if (hover->m_cell == cell)
            hover->Reset();
}

void CUIItemHoverInfo::Reset()
{
    m_cell = nullptr;
    m_item = nullptr;
    m_shown = false;
    InitItem(nullptr);
}

void CUIItemHoverInfo::Fit()
{
    if (!UIDesc)
        return;
    const float top = UIDesc->GetWndPos().y;
    const float max_h = (m_max_height > 0.f ? m_max_height : UI_BASE_HEIGHT) - top - m_bottom_indent;
    UIDesc->SetHeight(std::min(UIDesc->GetContentHeight(), max_h));
    UIDesc->ScrollToBegin();
    SetHeight(top + UIDesc->GetHeight() + m_bottom_indent);
    if (m_back)
        m_back->SetWndSize(Fvector2{GetWidth(), GetHeight()});
}

void CUIItemHoverInfo::Place()
{
    const Fvector2 cursor = GetUICursor()->GetCursorPosition();
    Fvector2 pos{cursor.x + m_offset.x, cursor.y + m_offset.y};
    if (pos.x + GetWidth() > UI_BASE_WIDTH)
        pos.x = cursor.x - m_offset.x - GetWidth();
    if (pos.y + GetHeight() > UI_BASE_HEIGHT)
        pos.y = UI_BASE_HEIGHT - GetHeight();
    pos.x = std::max(pos.x, 0.f);
    pos.y = std::max(pos.y, 0.f);

    Fvector2 parent_pos{};
    if (GetParent())
        GetParent()->GetAbsolutePos(parent_pos);
    SetWndPos(Fvector2{pos.x - parent_pos.x, pos.y - parent_pos.y});
}

void CUIItemHoverInfo::Update()
{
    if (m_cell && CUIDragDropListEx::m_drag_item)
        Reset(); // dragging: no popup until the next focus

    if (m_cell && !m_shown && Device.dwTimeGlobal >= m_focus_time + m_delay)
    {
        InitItem(m_item);
        if (on_init)
            on_init(*this, m_cell, m_item);
        Fit();
        m_shown = true;
    }

    if (m_shown)
        Place();

    inherited::Update();
}

void CUIItemHoverInfo::Draw()
{
    if (m_shown)
        inherited::Draw();
}
