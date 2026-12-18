#pragma once
#include "uiwindow.h"

class CInventoryItem;
class CUIStatic;
class CUIScrollView;
class CUIProgressBar;
class CUIWpnParams;
class CUIArtefactParams;
class CPhysicsShellHolder;

// extern const char * const 		fieldsCaptionColor;

class CUIItemInfo : public CUIWindow
{
private:
    typedef CUIWindow inherited;
    struct _desc_info
    {
        CGameFont* pDescFont;
        u32 uDescClr;
        bool bShowDescrText;
    } m_desc_info{};
    CInventoryItem* m_pInvItem;

public:
    CUIItemInfo();
    virtual ~CUIItemInfo();

    void Init(float x, float y, float width, float height, LPCSTR xml_name);
    void Init(LPCSTR xml_name);
    void InitItem(CInventoryItem* pInvItem);

    void TryAddWpnInfo(CPhysicsShellHolder& obj);
    void TryAddArtefactInfo(const shared_str& af_section);
    void TryAddCustomInfo(CPhysicsShellHolder& obj);

    virtual void Draw();
    bool m_b_force_drawing;
    CUIStatic* UIName;
    CUIStatic* UIWeight;
    CUIStatic* UICost;
    CUIStatic* UICondition;
    CUIScrollView* UIDesc;
    CUIProgressBar* UICondProgresBar;
    CUIWpnParams* UIWpnParams;
    CUIArtefactParams* UIArtefactParams;

    Fvector2 UIItemImageSize;
    CUIStatic* UIItemImage;
};
class CUIFrameWindow;
class CUICellItem;

// A popup with the item's info next to the cursor while it rests on an item cell (inventory, loot, trade). Optional: a window creates
// it only when its XML file exists (config\ui\item_hover_info.xml, _16 / _21 variants as usual). The XML = CUIItemInfo's nodes plus
// main_frame attributes delay (ms the cursor rests before it shows, 300), max_height (0 = the screen), offset_x / offset_y (from the
// cursor, 16 / 16), bottom_indent (below the description list, 8); and the optional frame window `background`, sized to the popup.
// The description list takes the height of its content.
class CUIItemHoverInfo : public CUIItemInfo
{
    typedef CUIItemInfo inherited;

    CUIFrameWindow* m_back{};
    CUICellItem* m_cell{};
    CInventoryItem* m_item{};
    u32 m_focus_time{};
    u32 m_delay{300};
    float m_max_height{}, m_bottom_indent{8.f};
    Fvector2 m_offset{16.f, 16.f};
    bool m_shown{};

    static xr_vector<CUIItemHoverInfo*> s_all;

    void Fit();
    void Place();

public:
    // called after the item's info is filled (the trade window sets its price)
    std::function<void(CUIItemHoverInfo&, CUICellItem*, CInventoryItem*)> on_init;

    virtual ~CUIItemHoverInfo();
    // attaches the popup to `parent` (draw it over the lists: call it after they are made); nullptr when the XML file is absent
    static CUIItemHoverInfo* Create(CUIWindow* parent, LPCSTR xml_name);
    // the focus of an inventory cell (CUIInventoryCellItem): the popup of the window the cell is in
    static void CellFocus(CUICellItem* cell, CInventoryItem* item, bool focus);
    static void CellGone(CUICellItem* cell);

    void Reset();
    virtual void Update();
    virtual void Draw();
};
