#include "stdafx.h"
#include "autoplaylist.h"
#include "playlist_utils.h"
#include "node_utils.h"
#include "tree_view_populator.h"

namespace {

bool is_windows_11_22h2_or_newer()
{
    static bool result = mmh::check_windows_10_build(22'621);
    return result;
}

} // namespace

LRESULT AlbumListWindow::on_message(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE: {
        s_instances.add_item(this);
        m_initialised = true;
        modeless_dialog_manager::g_add(wnd);

        m_item_colours.emplace(album_list_items_colours_client_id);
        m_dd_theme.reset(IsThemeActive() && IsAppThemed() ? OpenThemeData(wnd, VSCLASS_DRAGDROP) : nullptr);

        m_library_v3 = library_manager_v3::get();
        m_library_v3->service_query_t(m_library_v4);

        create_tree();
        create_filter();

        if (cfg_populate_on_init) {
            // Nocturne（2026-11-22）：開機時媒體庫還沒載完，下面 refresh_tree 會直接返回，等 on_library_initialized 在背景建。
            // 這種情況才跟 Columns UI 說「待建」，樹放好時再說「建好了」（announce_tree_ready）
            if (m_library_v4.is_valid() && !m_library_v4->is_initialized() && !m_tree_ready_announced) {
                m_tree_pending_announced = true;
                console::print(alp::tree_pending_marker);
            }
            refresh_tree();
        }

        if (m_library_v4.is_valid())
            m_library_v4->register_callback_v2(this);
        else
            m_library_v3->register_callback(this);

        break;
    }
    case WM_THEMECHANGED:
        m_dd_theme.reset(IsThemeActive() && IsAppThemed() ? OpenThemeData(wnd, VSCLASS_DRAGDROP) : nullptr);
        break;
    case WM_CTLCOLOREDIT: {
        cui::colours::helper colours(album_list_filter_colours_client_id);
        const auto dc = reinterpret_cast<HDC>(wp);
        SetTextColor(dc, colours.get_colour(cui::colours::colour_text));
        SetBkMode(dc, TRANSPARENT);

        // Nocturne：輸入框的底色要跟 paint_filter_strip 畫的圓角底完全一樣
        if (!s_filter_background_brush)
            s_filter_background_brush.reset(CreateSolidBrush(
                get_filter_fill_colour(colours.get_colour(cui::colours::colour_background),
                    m_item_colours->get_colour(cui::colours::colour_background))));

        return reinterpret_cast<LPARAM>(s_filter_background_brush.get());
    }
    case WM_SIZE:
        on_size(LOWORD(lp), HIWORD(lp));
        break;
    case WM_PAINT: {
        // Nocturne：只有搜尋框那一列是本視窗自己畫的，其餘都是子視窗
        PAINTSTRUCT ps{};
        const auto dc = BeginPaint(wnd, &ps);
        paint_filter_strip(dc);
        EndPaint(wnd, &ps);
        return 0;
    }
    case WM_SETCURSOR:
        if (reinterpret_cast<HWND>(wp) == wnd && LOWORD(lp) == HTCLIENT) {
            POINT pt{};
            GetCursorPos(&pt);
            ScreenToClient(wnd, &pt);
            if (is_over_filter_clear_button(pt)) {
                SetCursor(LoadCursor(nullptr, IDC_HAND));
                return TRUE;
            }
        }
        break;
    case WM_MOUSEMOVE: {
        const POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        // Nocturne：滑鼠在搜尋框那一列，垂直細捲軸維持粗的（2026-11-25，見 main_thin_scrollbar.cpp）
        note_thin_pointer_in_panel();
        set_filter_clear_hot(is_over_filter_clear_button(pt));
        if (m_filter_clear_hot && !m_filter_mouse_tracking) {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, wnd, 0};
            m_filter_mouse_tracking = TrackMouseEvent(&tme) != FALSE;
        }
        break;
    }
    case WM_MOUSELEAVE:
        m_filter_mouse_tracking = false;
        set_filter_clear_hot(false);
        break;
    case WM_LBUTTONDOWN: {
        // 點在搜尋框那一列：清除鈕→按下（放開時才清除）；其他地方→把焦點給輸入框
        const POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        if (is_over_filter_clear_button(pt)) {
            m_filter_clear_pressed = true;
            SetCapture(wnd);
            return 0;
        }
        const auto layout = get_filter_layout();
        if (m_wnd_edit && PtInRect(&layout.pill, pt)) {
            SetFocus(m_wnd_edit);
            return 0;
        }
        break;
    }
    case WM_LBUTTONUP:
        if (m_filter_clear_pressed) {
            m_filter_clear_pressed = false;
            ReleaseCapture();
            if (is_over_filter_clear_button({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}))
                clear_filter_text();
            return 0;
        }
        break;
    case WM_CAPTURECHANGED:
        m_filter_clear_pressed = false;
        break;
    case WM_TIMER:
        if (wp == EDIT_TIMER_ID) {
            refresh_tree(true);
            KillTimer(wnd, wp);
            m_timer = false;
        } else if (wp == PRESORT_TIMER_ID) {
            KillTimer(wnd, wp);
            start_presort();
            purge_stale_folder_playlists();
        }
        break;
    case WM_COMMAND:
        switch (wp) {
        case IDC_FILTER | (EN_CHANGE << 16):
            if (m_timer)
                KillTimer(m_wnd_edit, 500);
            m_timer = SetTimer(wnd, EDIT_TIMER_ID, 500, nullptr) != 0;
            // Nocturne：文字有無會影響清除鈕要不要畫
            invalidate_filter_clear_button();
            return TRUE;
        case IDCANCEL:
            // Nocturne：焦點在搜尋框時按 Esc：有文字就清除，沒有文字就把焦點還給樹狀清單（對話框處理會把 Esc 轉成 IDCANCEL）
            if (m_wnd_edit && GetFocus() == m_wnd_edit) {
                if (filter_has_text())
                    SetWindowText(m_wnd_edit, L"");
                else if (m_wnd_tv)
                    SetFocus(m_wnd_tv);
                return 0;
            }
            break;
        case IDC_FILTER | (EN_SETFOCUS << 16):
        case IDC_FILTER | (EN_KILLFOCUS << 16):
            // Nocturne：焦點進出會影響底下那條紅線
            invalidate_filter_strip();
            return 0;
        case IDOK:
            if (GetKeyState(VK_SHIFT) & KF_UP)
                alp::send_nodes_to_playlist(get_cleaned_selection(), false, false, m_view, shows_whole_folders());
            else if (GetKeyState(VK_CONTROL) & KF_UP)
                alp::send_nodes_to_playlist(get_cleaned_selection(), true, true, m_view, shows_whole_folders());
            else
                alp::send_nodes_to_playlist(get_cleaned_selection(), true, false, m_view, shows_whole_folders());
            return 0;
        }
        break;
    case WM_CONTEXTMENU:
        return on_wm_contextmenu({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
    case msg_resume_expand_redraw:
        // 保險：展開被取消或失敗時收不到 TVN_ITEMEXPANDED，重畫不能一直停著
        resume_expand_redraw(nullptr);
        return 0;
    case WM_NOTIFY: {
        auto hdr = reinterpret_cast<LPNMHDR>(lp);

        switch (hdr->idFrom) {
        case IDC_TREE: {
            const auto res = on_tree_view_wm_notify(hdr);
            if (res)
                return res.value();
            break;
        }
        }
        break;
    }
    case WM_DESTROY:
        // Nocturne：背景還在建的樹作廢；開機宣告過「待建」卻沒等到建好就被移除時，也要說一聲，Columns UI 才不會等到逾時
        ++m_tree_build_generation;
        announce_tree_ready();

        if (m_library_v4.is_valid())
            m_library_v4->unregister_callback_v2(this);
        else
            m_library_v3->unregister_callback(this);

        m_library_v4.reset();
        m_library_v3.reset();

        modeless_dialog_manager::g_remove(wnd);

        if (m_root)
            m_node_state = m_root->get_state(m_selection);

        destroy_tree(true);
        destroy_filter();
        m_selection_holder.release();
        m_root.reset();
        m_selection.clear();
        m_previous_selection.reset();
        m_cleaned_selection.reset();
        m_delayed_click_node.reset();

        m_direct_write_context.reset();
        m_drag_image_creator.reset();
        m_filter_render_target.reset();
        m_filter_d2d_factory.reset();

        m_dd_theme.reset();
        m_tree_view_theme.reset();

        s_instances.remove_item(this);

        if (s_instances.get_count() == 0) {
            s_filter_background_brush.reset();
            s_font.reset();
        }

        m_item_colours.reset();

        m_initialised = false;
        break;
    }
    return DefWindowProc(wnd, msg, wp, lp);
}

LRESULT AlbumListWindow::on_wm_contextmenu(POINT pt)
{
    enum {
        ID_SEND = 1,
        ID_ADD,
        ID_NEW,
        ID_AUTOSEND,
        ID_AUTOPLAYLIST,
        ID_REFRESH,
        ID_FILT,
        ID_CONF,
        ID_VIEW_BASE
    };

    const HMENU menu{CreatePopupMenu()};
    service_ptr_t<contextmenu_manager> p_menu_manager;
    HTREEITEM treeitem{nullptr};

    const auto is_from_keyboard = pt.x == -1 && pt.y == -1;

    if (is_from_keyboard) {
        treeitem = TreeView_GetSelection(m_wnd_tv);
        RECT rc;
        if (treeitem && TreeView_GetItemRect(m_wnd_tv, treeitem, &rc, TRUE)) {
            MapWindowPoints(m_wnd_tv, HWND_DESKTOP, reinterpret_cast<LPPOINT>(&rc), 2);

            pt.x = rc.left;
            pt.y = rc.top + (rc.bottom - rc.top) / 2;
        } else {
            GetMessagePos(&pt);
        }
    } else {
        TVHITTESTINFO ti{};
        ti.pt = pt;
        ScreenToClient(m_wnd_tv, &ti.pt);

        RECT client_rect{};
        GetClientRect(get_wnd(), &client_rect);

        if (!PtInRect(&client_rect, ti.pt))
            return 0;

        TreeView_HitTest(m_wnd_tv, &ti);
        if (ti.hItem && (ti.flags & TVHT_ONITEM)) {
            treeitem = ti.hItem;
        }
    }

    const auto& views = get_views();

    HMENU menu_view = CreatePopupMenu();
    const size_t view_count = views.get_count();

    uAppendMenu(menu_view, MF_STRING | (!stricmp_utf8(directory_structure_view_name, m_view) ? MF_CHECKED : 0),
        ID_VIEW_BASE + 0, directory_structure_view_name);

    std::vector<std::string> view_names;
    view_names.emplace_back(directory_structure_view_name);

    for (size_t i = 0; i < view_count; i++) {
        auto view_name = views.get_name(i);
        view_names.emplace_back(view_name);
        uAppendMenu(menu_view, MF_STRING | (!stricmp_utf8(view_name, m_view) ? MF_CHECKED : 0), ID_VIEW_BASE + i + 1,
            view_name);
    }

    const int IDM_MANAGER_BASE = ID_VIEW_BASE + gsl::narrow<int>(view_names.size());

    uAppendMenu(menu, MF_STRING | MF_POPUP, reinterpret_cast<UINT_PTR>(menu_view), "View");

    if (!m_populated && !cfg_populate_on_init)
        uAppendMenu(menu, MF_STRING, ID_REFRESH, "Populate");
    uAppendMenu(menu, MF_STRING | (m_filter ? MF_CHECKED : 0), ID_FILT, "Filter");
    uAppendMenu(menu, MF_STRING, ID_CONF, "Settings");

    const bool show_shortcuts = standard_config_objects::query_show_keyboard_shortcuts_in_menus();

    TVITEMEX tvi{};
    tvi.hItem = treeitem;
    tvi.mask = TVIF_HANDLE | TVIF_PARAM | TVIF_STATE;
    tvi.stateMask = TVIS_SELECTED;
    TreeView_GetItem(m_wnd_tv, &tvi);

    if (is_from_keyboard && !(tvi.state & TVIS_SELECTED))
        treeitem = nullptr;

    const auto click_node = treeitem && tvi.lParam ? reinterpret_cast<Node*>(tvi.lParam)->shared_from_this() : nullptr;

    if (click_node && !m_selection.contains(click_node)) {
        deselect_selected_nodes();
        manually_select_tree_item(treeitem, true);
    }

    const auto nodes
        = click_node && m_selection.contains(click_node) ? get_cleaned_selection() : std::vector<node_ptr>{};

    const auto tracks_holder = alp::get_node_tracks(nodes);

    if (treeitem && !nodes.empty()) {
        uAppendMenu(menu, MF_SEPARATOR, 0, "");
        uAppendMenu(menu, MF_STRING, ID_SEND, (show_shortcuts ? "&Send to playlist\tEnter" : "&Send to playlist"));
        uAppendMenu(menu, MF_STRING, ID_ADD, show_shortcuts ? "&Add to playlist\tShift+Enter" : "&Add to playlist");
        uAppendMenu(
            menu, MF_STRING, ID_NEW, show_shortcuts ? "Send to &new playlist\tCtrl+Enter" : "Send to &new playlist");
        uAppendMenu(menu, MF_STRING, ID_AUTOSEND, "Send to &autosend playlist");
        uAppendMenu(menu, MF_STRING, ID_AUTOPLAYLIST, "Create a&utoplaylist");
        uAppendMenu(menu, MF_SEPARATOR, 0, "");

        contextmenu_manager::g_create(p_menu_manager);

        if (p_menu_manager.is_valid()) {
            p_menu_manager->init_context(tracks_holder.tracks(), 0);
            p_menu_manager->win32_build_menu(menu, IDM_MANAGER_BASE, -1);
            menu_helpers::win32_auto_mnemonics(menu);
        }
    }

    const int cmd
        = TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_NONOTIFY | TPM_RETURNCMD, pt.x, pt.y, 0, get_wnd(), nullptr);
    DestroyMenu(menu);

    if (cmd > 0) {
        if (p_menu_manager.is_valid() && cmd >= IDM_MANAGER_BASE) {
            p_menu_manager->execute_by_id(cmd - IDM_MANAGER_BASE);
        } else if (cmd >= ID_VIEW_BASE) {
            const unsigned view_index = cmd - ID_VIEW_BASE;
            if (view_index < view_names.size()) {
                set_view(view_names[view_index].c_str());
            }
        } else if (cmd < ID_VIEW_BASE) {
            switch (cmd) {
            case ID_NEW:
                alp::send_nodes_to_playlist(nodes, true, true, m_view, shows_whole_folders());
                break;
            case ID_SEND:
                alp::send_nodes_to_playlist(nodes, true, false, m_view, shows_whole_folders());
                break;
            case ID_ADD:
                alp::send_nodes_to_playlist(nodes, false, false, m_view, shows_whole_folders());
                break;
            case ID_AUTOSEND:
                alp::send_nodes_to_autosend_playlist(nodes, m_view, shows_whole_folders(), true);
                break;
            case ID_AUTOPLAYLIST:
                create_autoplaylist(nodes);
                break;
            case ID_CONF:
                static_api_ptr_t<ui_control>()->show_preferences(album_list_panel_preferences_page_id);
                break;
            case ID_FILT:
                m_filter = !m_filter;
                create_or_destroy_filter();
                break;
            case ID_REFRESH:
                if (!m_populated && !cfg_populate_on_init)
                    refresh_tree();
                break;
            }
        }
    }

    p_menu_manager.release();
    return 0;
}

std::optional<LRESULT> AlbumListWindow::on_tree_view_wm_notify(LPNMHDR hdr)
{
    switch (hdr->code) {
    case TVN_ITEMCHANGING: {
        auto nmtvic = reinterpret_cast<NMTVITEMCHANGE*>(hdr);
        if (m_processing_multiselect && (nmtvic->uStateOld & TVIS_SELECTED) && !(nmtvic->uStateNew & TVIS_SELECTED)) {
            return TRUE;
        }
        return FALSE;
    }
    case TVN_ITEMCHANGED: {
        const auto nmtvic = reinterpret_cast<NMTVITEMCHANGE*>(hdr);
        const auto was_selected = (nmtvic->uStateOld & TVIS_SELECTED) != 0;
        const auto is_selected = (nmtvic->uStateNew & TVIS_SELECTED) != 0;

        if (was_selected == is_selected)
            break;

        auto node = reinterpret_cast<Node*>(nmtvic->lParam)->shared_from_this();

        m_cleaned_selection.reset();

        if (is_selected)
            m_selection.emplace(node);
        else
            m_selection.erase(node);

        break;
    }
    case TVN_GETDISPINFO: {
        auto param = reinterpret_cast<LPNMTVDISPINFO>(hdr);
        node_ptr p_node = reinterpret_cast<Node*>(param->item.lParam)->shared_from_this();
        auto text = m_node_formatter.format(p_node);
        wcsncpy_s(param->item.pszText, param->item.cchTextMax, text, _TRUNCATE);
        break;
    }
    case TVN_ITEMEXPANDING: {
        auto param = reinterpret_cast<LPNMTREEVIEW>(hdr);
        node_ptr p_node = reinterpret_cast<Node*>(param->itemNew.lParam)->shared_from_this();

        // Nocturne（2026-11-18）：原生樹展開時分兩步：先把展開點以下的內容整塊往下搬（直接搬螢幕上的像素），下一次重畫才把
        // 空出來的地方畫上子項目。兩步之間剛好換一格畫面的話，看得到「下面搬走了、中間一片空白、邊緣有殘影」（219 錄影逐格看到
        // 展開都有這一格，收合是一步到位沒有）。所以展開前暫停重畫，展開完（TVN_ITEMEXPANDED）一次重畫成最終畫面；
        // 樹有雙緩衝，一次重畫不會閃。「展開時收合其他節點」也包在裡面，一起變成一格
        // 收合也要（2026-11-18 第二版）：快速開關時錄到收合也有一格破圖。內容超出一頁時，收合讓垂直捲軸消失，
        // 細捲軸當場把樹視窗改大小、換裁切區域，下面那段沒畫好就先顯示出來（被拉成直條紋）。單次展開收合比較少碰到
        pause_expand_redraw(param->itemNew.hItem);

        if (!p_node->m_children_inserted) {
            TreeViewPopulator::s_setup_children(m_wnd_tv, p_node);
        }

        if (cfg_collapse_other_nodes_on_expansion && param->action == TVE_EXPAND) {
            collapse_other_nodes(p_node);
            TreeView_EnsureVisible(m_wnd_tv, param->itemNew.hItem);
        }
        break;
    }
    case TVN_ITEMEXPANDED: {
        auto param = reinterpret_cast<LPNMTREEVIEW>(hdr);
        node_ptr p_node = reinterpret_cast<Node*>(param->itemNew.lParam)->shared_from_this();
        p_node->set_expanded((param->action & TVE_EXPAND) != 0);
        resume_expand_redraw(param->itemNew.hItem);
        break;
    }
    case TVN_SELCHANGING: {
        if (m_processing_multiselect)
            break;

        const auto nmtv = reinterpret_cast<LPNMTREEVIEW>(hdr);
        const node_ptr node = reinterpret_cast<Node*>(nmtv->itemNew.lParam)->shared_from_this();
        deselect_selected_nodes(node);
        break;
    }
    case TVN_SELCHANGED: {
        if (m_processing_multiselect)
            break;

        const auto param = reinterpret_cast<LPNMTREEVIEW>(hdr);

        if (param->action == TVC_BYMOUSE || param->action == TVC_BYKEYBOARD)
            autosend();

        update_selection_holder();
        break;
    }
    case NM_CUSTOMDRAW: {
        const auto nmtvcd = (LPNMTVCUSTOMDRAW)(hdr);

        switch (nmtvcd->nmcd.dwDrawStage) {
        case CDDS_PREPAINT:
            if (m_item_colours->get_themed() && !is_windows_11_22h2_or_newer())
                return CDRF_DODEFAULT;
            return CDRF_NOTIFYITEMDRAW;
        case CDDS_ITEMPREPAINT: {
            const auto is_themed = m_item_colours->get_themed();
            const auto is_window_focused = GetFocus() == hdr->hwndFrom;
            const auto is_selected = (nmtvcd->nmcd.uItemState & CDIS_SELECTED) != 0;
            const auto is_drop_highlighted
                = (TreeView_GetItemState(hdr->hwndFrom, nmtvcd->nmcd.dwItemSpec, TVIS_DROPHILITED) & TVIS_DROPHILITED)
                != 0;

            if (is_selected || is_drop_highlighted) {
                const auto non_themed_text_colour = is_window_focused
                    ? m_item_colours->get_colour(cui::colours::colour_selection_text)
                    : m_item_colours->get_colour(cui::colours::colour_inactive_selection_text);
                const auto non_themed_background_colour = is_window_focused
                    ? m_item_colours->get_colour(cui::colours::colour_selection_background)
                    : m_item_colours->get_colour(cui::colours::colour_inactive_selection_background);

                nmtvcd->clrText = non_themed_text_colour;
                nmtvcd->clrTextBk = non_themed_background_colour;

                if (!(is_themed || cui::colours::is_dark_mode_active()))
                    return CDRF_DODEFAULT;

                SaveDC(nmtvcd->nmcd.hdc);

                RECT item_rect{};
                TreeView_GetItemRect(
                    nmtvcd->nmcd.hdr.hwndFrom, reinterpret_cast<HTREEITEM>(nmtvcd->nmcd.dwItemSpec), &item_rect, TRUE);

                ExcludeClipRect(
                    nmtvcd->nmcd.hdc, item_rect.left - 2, item_rect.top, item_rect.right + 2, item_rect.bottom);

                return CDRF_NOTIFYPOSTPAINT;
            }
            return CDRF_DODEFAULT;
        }
        case CDDS_ITEMPOSTPAINT: {
            const auto is_themed = m_item_colours->get_themed();
            const auto is_window_focused = GetFocus() == hdr->hwndFrom;

            COLORREF themed_text_colour{};
            RECT item_rect{};
            TreeView_GetItemRect(
                nmtvcd->nmcd.hdr.hwndFrom, reinterpret_cast<HTREEITEM>(nmtvcd->nmcd.dwItemSpec), &item_rect, TRUE);
            InflateRect(&item_rect, 2, 0);

            RestoreDC(nmtvcd->nmcd.hdc, -1);

            if (is_themed) {
                const auto part_id = TVP_TREEITEM;
                const auto state_id = is_window_focused ? TREIS_SELECTED : TREIS_SELECTEDNOTFOCUS;

                RECT background_rect{item_rect};
                InflateRect(&background_rect, 1, 1);

                DrawThemeBackground(
                    m_tree_view_theme.get(), nmtvcd->nmcd.hdc, part_id, state_id, &background_rect, &item_rect);

                GetThemeColor(m_tree_view_theme.get(), part_id, state_id, TMT_TEXTCOLOR, &themed_text_colour);
            } else {
                wil::unique_hbrush brush(CreateSolidBrush(nmtvcd->clrTextBk));
                FillRect(nmtvcd->nmcd.hdc, &item_rect, brush.get());
            }

            // Tree view does not display more than 260 code units (including null terminator)
            std::array<wchar_t, 260> text{};
            TVITEMEX tvi{};
            tvi.mask = TVIF_TEXT;
            tvi.hItem = reinterpret_cast<HTREEITEM>(nmtvcd->nmcd.dwItemSpec);
            tvi.cchTextMax = gsl::narrow<int>(text.size());
            tvi.pszText = text.data();
            TreeView_GetItem(nmtvcd->nmcd.hdr.hwndFrom, &tvi);

            SetTextColor(nmtvcd->nmcd.hdc, is_themed ? themed_text_colour : nmtvcd->clrText);
            SetBkMode(nmtvcd->nmcd.hdc, TRANSPARENT);
            DrawTextEx(nmtvcd->nmcd.hdc, text.data(), gsl::narrow<int>(wcsnlen(text.data(), text.size())), &item_rect,
                DT_CENTER | DT_NOPREFIX | DT_SINGLELINE | DT_VCENTER, nullptr);

            return CDRF_DODEFAULT;
        }
        }

        break;
    }
    }
    return {};
}
