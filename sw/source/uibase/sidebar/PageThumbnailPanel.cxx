/* -*- Mode: C++; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */
#include <PageThumbnailPanel.hxx>
#include <cmdid.h>
#include <doc.hxx>
#include <docsh.hxx>
#include <edtwin.hxx>
#include <IDocumentState.hxx>
#include <pagefrm.hxx>
#include <rootfrm.hxx>
#include <printdata.hxx>
#include <strings.hrc>
#include <swmodule.hxx>
#include <swtypes.hxx>
#include <view.hxx>
#include <viewopt.hxx>
#include <wrtsh.hxx>
#include <comphelper/lok.hxx>
#include <comphelper/scopeguard.hxx>
#include <sfx2/bindings.hxx>
#include <sfx2/dockwin.hxx>
#include <sfx2/chalign.hxx>
#include <sfx2/viewfrm.hxx>
#include <vcl/bitmap.hxx>
#include <vcl/mapmod.hxx>
#include <vcl/settings.hxx>
#include <vcl/svapp.hxx>
#include <vcl/timer.hxx>
#include <vcl/virdev.hxx>
#include <vcl/vclptr.hxx>
#include <vcl/wall.hxx>
#include <vcl/weld/Box.hxx>
#include <vcl/weld/Builder.hxx>
#include <vcl/weld/Button.hxx>
#include <vcl/weld/TreeView.hxx>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <map>
#include <set>
#include <tuple>

namespace
{
constexpr tools::Long MaxWidth = 142;
constexpr tools::Long MaxHeight = 190;
constexpr std::size_t MaxCachedPages = 24;
constexpr auto EditDelay = std::chrono::milliseconds(600);

// Resolve by binding identity, not globally active document. Never retain frame
// pointers across render ticks.
SwView* FindView(SfxBindings& rBindings)
{
    for (SwView* pView = SwModule::GetFirstView(); pView; pView = SwModule::GetNextView(pView))
        if (&pView->GetViewFrame().GetBindings() == &rBindings)
            return pView;
    return nullptr;
}

Bitmap RenderPage(SwView& rView, sal_uInt16 nPage)
{
    SwWrtShell& rShell = rView.GetWrtShell();
    if (!rView.GetDocShell() || rShell.ActionPend() || rShell.IsInEndAction() || rShell.IsPaintInProgress()
        || rShell.GetViewOptions()->getBrowseMode() || !rShell.GetLayout())
        return {};

    const SwPageFrame* pPage = nullptr;
    for (const SwFrame* pFrame = rShell.GetLayout()->GetLower(); pFrame;
         pFrame = pFrame->GetNext())
    {
        if (!pFrame->IsPageFrame())
            continue;
        const auto* pCandidate = static_cast<const SwPageFrame*>(pFrame);
        if (pCandidate->GetPhyPageNum() == nPage)
        {
            pPage = pCandidate;
            break;
        }
    }
    if (!pPage)
        return {};

    // Copy geometry first: PrtOle2 can update the shared layout.
    const SwRect aPage(pPage->getFrameArea());
    const bool bEmpty = pPage->IsEmptyPage();
    if (aPage.Width() <= 0 || aPage.Height() <= 0)
        return {};
    ScopedVclPtrInstance<VirtualDevice> xDevice;
    const Size aNatural = xDevice->LogicToPixel(aPage.SSize(), MapMode(MapUnit::MapTwip));
    if (aNatural.Width() <= 0 || aNatural.Height() <= 0)
        return {};
    const double fScale = std::min(double(MaxWidth) / aNatural.Width(),
                                   double(MaxHeight) / aNatural.Height());
    const Size aSize(std::max<tools::Long>(1, std::lround(aNatural.Width() * fScale)),
                     std::max<tools::Long>(1, std::lround(aNatural.Height() * fScale)));
    if (!xDevice->SetOutputSizePixel(aSize))
        return {};
    xDevice->SetBackground(Wallpaper(COL_WHITE));
    xDevice->Erase();

    if (!bEmpty)
    {
        xDevice->SetMapMode(MapMode(MapUnit::MapTwip,
                                    Point(-aPage.Pos().X(), -aPage.Pos().Y()),
                                    fScale, fScale));
        // Same off-screen path as SwDocShell::Draw (OLE/save thumbnail).
        // Do not use PaintTile, which alters editor zoom and tiled mode.
        ModifyBlocker_Impl aBlocker(rView.GetDocShell());
        auto& rState = rShell.GetDoc()->getIDocumentState();
        const bool bEnableModified = rState.IsEnableSetModified();
        rState.SetEnableSetModified(false);
        comphelper::ScopeGuard aRestore([&] { rState.SetEnableSetModified(bEnableModified); });
        SwPrintData aOptions;
        aOptions.SetPrintGraphic(true);
        aOptions.SetPrintPageBackground(true);
        aOptions.SetPrintBlackFont(false);
        SwViewShell::PrtOle2(rShell.GetDoc(), rShell.GetViewOptions(), aOptions,
                            *xDevice, aPage.SVRect(), true);
    }
    xDevice->EnableMapMode(false);
    return xDevice->GetBitmap(Point(), aSize);
}

class PageThumbnailPanel final : public SfxDockingWindow
{
    std::unique_ptr<weld::TreeView> m_xList;
    std::unique_ptr<weld::Button> m_xRefresh;
    AutoTimer m_aTimer{"WriterPageThumbnailTimer"};
    std::map<sal_uInt16, Bitmap> m_aCache;
    // Identity token only: never dereference after the view is destroyed.
    const SwView* m_pViewToken = nullptr;
    sal_uInt16 m_nPages = 0;
    sal_uInt16 m_nSelected = 0;
    sal_uInt64 m_nRevision = 0;
    bool m_bUpdating = false;
    bool m_bCacheDirty = false;
    std::chrono::steady_clock::time_point m_aRenderAfter{};

    void ClearCache()
    {
        m_aCache.clear();
        m_bCacheDirty = false;
        m_xList->queue_draw();
    }

    void Rebuild(sal_uInt16 nPages)
    {
        m_bUpdating = true;
        m_nPages = nPages;
        m_nSelected = 0;
        m_xList->freeze();
        m_xList->clear();
        for (sal_Int32 nPage = 1; nPage <= nPages; ++nPage)
        {
            const OUString aPage = OUString::number(nPage);
            m_xList->append(aPage, SwResId(STR_ACCESS_PAGE_NAME).replaceFirst(u"$(ARG1)", aPage));
        }
        m_xList->thaw();
        m_bUpdating = false;
        ClearCache();
    }

    void SyncSelection(SwWrtShell& rShell)
    {
        sal_uInt16 nPhysical = 0, nVirtual = 0;
        rShell.GetPageNum(nPhysical, nVirtual, true, false);
        if (nPhysical == m_nSelected || nPhysical == 0 || nPhysical > m_nPages)
            return;
        m_nSelected = nPhysical;
        m_bUpdating = true;
        m_xList->select(nPhysical - 1);
        m_xList->scroll_to_row(nPhysical - 1);
        m_bUpdating = false;
    }

    DECL_LINK(Tick, Timer*, void);
    DECL_LINK(Refresh, weld::Button&, void);
    DECL_LINK(SelectPage, weld::ItemView&, void);
    DECL_LINK(RowSize, weld::TreeView::get_size_args, Size);
    DECL_LINK(RenderRow, weld::TreeView::render_args, void);

public:
    PageThumbnailPanel(SfxBindings& rBindings, SfxChildWindow* pChildWin,
                       vcl::Window* pParent, SfxChildWinInfo& rInfo)
        : SfxDockingWindow(rBindings, pChildWin, pParent, u"PageThumbnailPanel"_ustr,
                           u"modules/swriter/ui/pagethumbnails.ui"_ustr)
        , m_xList(m_xBuilder->weld_tree_view(u"pages"_ustr))
        , m_xRefresh(m_xBuilder->weld_button(u"refresh"_ustr))
    {
        SetText(SwResId(STR_PAGE_THUMBNAILS));
        SetOutputSizePixel(Size(210, 450));
        SetMinOutputSizePixel(Size(180, 220));
        m_xList->connect_custom_get_size(LINK(this, PageThumbnailPanel, RowSize));
        m_xList->connect_custom_render(LINK(this, PageThumbnailPanel, RenderRow));
        // Same model/column convention as QuickFindPanel.
        m_xList->set_column_custom_renderer(1, true);
        m_xList->connect_selection_changed(LINK(this, PageThumbnailPanel, SelectPage));
        m_xRefresh->connect_clicked(LINK(this, PageThumbnailPanel, Refresh));
        Initialize(rInfo);
        m_aTimer.SetTimeout(180);
        m_aTimer.SetInvokeHandler(LINK(this, PageThumbnailPanel, Tick));
        m_aTimer.Start();
    }

    virtual ~PageThumbnailPanel() override { disposeOnce(); }
    void dispose() override
    {
        m_aTimer.Stop();
        m_aTimer.ClearInvokeHandler();
        m_aCache.clear();
        m_xList.reset();
        m_xRefresh.reset();
        SfxDockingWindow::dispose();
    }

    void StateChanged(StateChangedType eChange) override
    {
        SfxDockingWindow::StateChanged(eChange);
        if (!m_xList)
            return;
        if (eChange == StateChangedType::InitShow || eChange == StateChangedType::Visible)
        {
            if (IsVisible())
                m_aTimer.Start();
            else
                m_aTimer.Stop();
        }
    }
};

IMPL_LINK_NOARG(PageThumbnailPanel, Tick, Timer*, void)
{
    // All layout operations run on the main VCL thread, never during cell paint.
    if (comphelper::LibreOfficeKit::isActive() || !IsReallyVisible() || !m_xList || m_bUpdating)
        return;
    SwView* pView = FindView(GetBindings());
    if (!pView || !pView->GetWrtShellPtr())
    {
        if (m_pViewToken || m_nPages)
        {
            m_pViewToken = nullptr;
            Rebuild(0);
        }
        return;
    }
    SwWrtShell& rShell = pView->GetWrtShell();
    if (rShell.GetViewOptions()->getBrowseMode() || !rShell.GetLayout())
    {
        if (m_nPages)
            Rebuild(0);
        return;
    }
    if (rShell.ActionPend() || rShell.IsInEndAction() || rShell.IsPaintInProgress())
        return;

    const auto aNow = std::chrono::steady_clock::now();
    const sal_uInt64 nRevision = rShell.GetDoc()->getIDocumentState().GetModificationSerial();
    const sal_uInt16 nPages = rShell.GetPageCount();
    if (m_pViewToken != pView || nPages != m_nPages)
    {
        m_pViewToken = pView;
        m_nRevision = nRevision;
        Rebuild(nPages);
        m_aRenderAfter = aNow + EditDelay;
    }
    else if (m_nRevision != nRevision)
    {
        m_nRevision = nRevision;
        m_bCacheDirty = true;
        m_aRenderAfter = aNow + EditDelay;
    }
    SyncSelection(rShell);
    if (aNow < m_aRenderAfter)
        return;

    if (m_bCacheDirty)
        ClearCache();

    std::set<sal_uInt16> aVisible;
    m_xList->visible_foreach([&](weld::TreeIter& rIter) {
        const sal_Int32 n = m_xList->get_id(rIter).toInt32();
        if (n > 0 && n <= m_nPages)
            aVisible.insert(static_cast<sal_uInt16>(n));
        return aVisible.size() >= MaxCachedPages;
    });
    std::erase_if(m_aCache, [&](const auto& rEntry) { return !aVisible.contains(rEntry.first); });
    // Render one visible page per activation; an empty bitmap remains a
    // placeholder until refresh, edit, or leaving this viewport.
    for (sal_uInt16 nPage : aVisible)
    {
        if (m_aCache.contains(nPage))
            continue;
        m_aCache.emplace(nPage, RenderPage(*pView, nPage));
        m_xList->queue_draw();
        break;
    }
}

IMPL_LINK_NOARG(PageThumbnailPanel, Refresh, weld::Button&, void)
{
    ClearCache();
    m_aRenderAfter = std::chrono::steady_clock::now();
}

IMPL_LINK_NOARG(PageThumbnailPanel, SelectPage, weld::ItemView&, void)
{
    if (m_bUpdating)
        return;
    SwView* pView = FindView(GetBindings());
    const sal_Int32 nIndex = m_xList->get_selected_index();
    if (!pView || !pView->GetWrtShellPtr() || pView != m_pViewToken || nIndex < 0
        || nIndex >= m_nPages)
        return;
    auto& rShell = pView->GetWrtShell();
    const auto nPage = static_cast<sal_uInt16>(nIndex + 1);
    if (nPage > rShell.GetPageCount() || rShell.GetViewOptions()->getBrowseMode())
        return;
    // Match the native Navigator: keep cursor scrolling from placing the
    // target at the bottom of the viewport, then align its page to the top.
    const bool bWasLocked = rShell.IsViewLocked();
    rShell.LockView(true);
    comphelper::ScopeGuard aRestoreView([&] { rShell.LockView(bWasLocked); });
    if (rShell.GotoPage(nPage, false))
    {
        m_nSelected = nPage;
        pView->GetEditWin().GrabFocus();
        const Point aPageTop(pView->GetVisArea().Left(), rShell.GetPagePos(nPage).Y());
        pView->SetVisArea(aPageTop);
    }
    else
    {
        m_nSelected = 0;
        SyncSelection(rShell);
    }
}

IMPL_LINK_NOARG(PageThumbnailPanel, RowSize, weld::TreeView::get_size_args, Size)
{
    return Size(MaxWidth + 20, MaxHeight + 34);
}

IMPL_LINK(PageThumbnailPanel, RenderRow, weld::TreeView::render_args, aArgs, void)
{
    auto& rDevice = std::get<0>(aArgs);
    const auto& rRect = std::get<1>(aArgs);
    const bool bSelected = std::get<2>(aArgs);
    const auto& rId = std::get<3>(aArgs);
    const auto& rStyle = Application::GetSettings().GetStyleSettings();
    const auto nPage = static_cast<sal_uInt16>(rId.toInt32());
    const auto aIt = m_aCache.find(nPage);
    auto aGuard = rDevice.ScopedPush(vcl::PushFlags::ALL);
    rDevice.SetLineColor();
    rDevice.SetFillColor(bSelected ? rStyle.GetHighlightColor() : rStyle.GetFieldColor());
    rDevice.DrawRect(rRect);
    const auto nCenter = rRect.Left() + rRect.GetWidth() / 2;
    if (aIt != m_aCache.end() && !aIt->second.IsEmpty())
    {
        const auto aSize = aIt->second.GetSizePixel();
        rDevice.DrawBitmap(Point(nCenter - aSize.Width() / 2,
                                  rRect.Top() + (MaxHeight - aSize.Height()) / 2 + 4),
                           aIt->second);
    }
    else
    {
        rDevice.SetFillColor(COL_WHITE);
        rDevice.DrawRect(tools::Rectangle(Point(nCenter - MaxWidth / 2, rRect.Top() + 4),
                                          Size(MaxWidth, MaxHeight)));
    }
    rDevice.SetTextColor(bSelected ? rStyle.GetHighlightTextColor() : rStyle.GetFieldTextColor());
    rDevice.DrawText(tools::Rectangle(Point(rRect.Left(), rRect.Top() + MaxHeight + 6),
                                      Size(rRect.GetWidth(), 24)),
                     rId, DrawTextFlags::Center | DrawTextFlags::VCenter);
}
}

SFX_IMPL_DOCKINGWINDOW(SwPageThumbnailWrapper, FN_PAGE_THUMBNAILS);

SwPageThumbnailWrapper::SwPageThumbnailWrapper(vcl::Window* pParent, sal_uInt16 nId,
                                               SfxBindings& rBindings, SfxChildWinInfo& rInfo)
    : SfxChildWindow(pParent, nId)
{
    SetAlignment(SfxChildAlignment::LEFT);
    // Retain the panel on temporary context/visibility changes, like Quick Find
    // and the Draw/Impress page panes. Explicit closing still uses SfxWorkWindow.
    SetHideNotDelete(true);
    SetWindow(VclPtr<PageThumbnailPanel>::Create(rBindings, this, pParent, rInfo));
    rBindings.Invalidate(FN_PAGE_THUMBNAILS);
}

/* vim:set shiftwidth=4 softtabstop=4 expandtab: */
