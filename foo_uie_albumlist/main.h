#pragma once

#include "node_formatter.h"
#include "node_utils.h"
#include "playlist_utils.h"

#define IDC_TREE 1000
#define IDC_FILTER 1001
#define EDIT_TIMER_ID 2001
#define PRESORT_TIMER_ID 2002

namespace alp {

struct SavedScrollPosition {
    int horizontal_position{};
    int vertical_position{};
    int vertical_max{};
};

// Nocturne（2026-11-22）：開機時寫到 Console 給自編版 Columns UI 看的暗號。面板建立時說「待建」，第一次把樹放好後說「建好了」；
// Columns UI 有收到「待建」就等標頭網頁和資料夾樹都好了才淡入主視窗。字串不能含「[Nocturne] ready」（那是標頭網頁的暗號）
constexpr auto tree_pending_marker = "[Nocturne] albumlist tree pending";
constexpr auto tree_ready_marker = "[Nocturne] albumlist tree built";

} // namespace alp

extern const char* directory_structure_view_name;

enum class ClickAction {
    none_or_default,
    send_to_playlist,
    add_to_playlist,
    send_to_new_playlist,
    send_to_autosend_playlist
};

class AlbumListWindow
    : public uie::container_uie_window_v3
    , public library_callback_dynamic
    , public library_callback_v2_dynamic {
    friend class font_notify;
    friend class Node;

public:
    static void s_update_all_tree_colours();
    static void s_update_all_tree_themes();
    static void s_update_all_edit_themes();
    static void s_update_all_edit_colours();
    static void s_update_all_item_heights();
    static void s_update_all_indents();
    static void s_update_all_labels();
    static void s_mark_tracks_unsorted();
    static void s_update_all_showhscroll();
    static void s_update_all_fonts();
    static void s_update_all_show_root_expand_button();
    static void s_refresh_all();
    static void s_on_view_script_change(const char* p_view_before, const char* p_view);
    static void s_update_all_window_frames();

    // Nocturne：主選單命令「搜尋專輯清單」的實作。找到一個 Album list 面板，必要時先收回展開的播放頁、顯示面板與搜尋框，
    // 然後把焦點給搜尋框並全選文字。沒有任何 Album list 面板時回傳 false
    static bool s_focus_filter();

    // Nocturne（2026-12-09）：主選單命令「回到正在播放的資料夾」的實作，對第一個有視窗的 Album list 面板做。
    // 有做事回傳 true；沒在播、歌不在媒體庫、找不到節點時什麼都不做，回傳 false
    static bool s_go_to_playing_folder();

    ~AlbumListWindow();

    bool is_bydir() const;
    const char* get_hierarchy() const;
    const char* get_view() const;
    void set_view(const char* view);
    void toggle_show_filter();

    void create_or_destroy_filter();
    void create_filter(bool set_focus = false);
    void destroy_filter();
    void create_tree();
    void destroy_tree(bool should_save_scroll_position);
    void recreate_tree(bool save_state);

    void save_scroll_position() const;
    void restore_scroll_position();
    void on_size(unsigned cx, unsigned cy);
    void on_size();

    void refresh_tree(bool preserve_state = false);
    void update_tree(metadb_handle_list_t<pfc::alloc_fast_aggressive>& to_add,
        metadb_handle_list_t<pfc::alloc_fast_aggressive>& to_remove, bool preserve_existing);
    void build_nodes(metadb_handle_list_t<pfc::alloc_fast_aggressive>& tracks, bool preserve_existing = false);
    void remove_nodes(metadb_handle_list_t<pfc::alloc_fast_aggressive>& p_tracks);
    // Nocturne（2026-11-22）：開機第一次建樹改在背景算，主執行緒只放進樹狀清單（見 main_tree_builder.cpp）
    void refresh_tree_in_background();
    // Nocturne（2026-12-16）：背景建樹時順便排好的大資料夾（見 refresh_tree_in_background），回主執行緒印在 Console
    struct BuildPresortStats {
        bool attempted{};
        bool failed{};
        // 2026-12-16：樹建好後等了上限還沒排完，樹先交出去，排完再換上（見 on_late_presort_done）
        bool late{};
        size_t folders{};
        double sort_seconds{};
        double wait_seconds{};
        double pick_seconds{};
    };
    void on_background_tree_built(node_ptr root, std::optional<std::string> error, uint64_t generation,
        double build_seconds, BuildPresortStats presort);
    void setup_tree_items();
    // Nocturne（2026-12-13）：增量更新時子節點順序變了的那幾層（見 Node::reorder_children_after_change），
    // 樹上已有的項目照節點順序重排。用 TVM_SORTCHILDRENCB，不刪項目，選取、展開、焦點不變，也不會觸發送歌
    void resort_tree_children();
    void announce_tree_ready();
    // Nocturne（2026-12-13）：大資料夾在背景先排好。開機後、或加減檔案後第一次點大資料夾要先排序
    // （219 實測 01. 日文歌 5 萬首多約 80 ms）。樹項目設好之後排一個計時，到了就把還沒排過的大節點
    // 各複製一份曲目清單交給背景排，排完回主執行緒換上（節點期間沒變才換，見 Node::adopt_sorted_tracks）。
    // 開機那一次（2026-12-16 起）在背景建樹時就跟建樹同時排好了，計時到了通常沒有要排的；
    // 計時排序管的是之後的增減，和背景建樹期間排隊的增減影響到的資料夾
    struct PresortJob {
        std::weak_ptr<Node> node;
        metadb_handle_list tracks;
        uint32_t version{};
        bool sorted{};
    };
    void schedule_presort();
    // PRESORT_TIMER_ID 到了：開機那次短的只排序，一般的排序＋清專用清單
    void on_presort_timer();
    void start_presort();
    void on_presort_done(std::vector<PresortJob>& jobs, double seconds);
    // 開機背景建樹沒等到全曲庫排序、先交了樹：排完挑好的各大資料夾回主執行緒換上，
    // 跟計時排序一樣節點期間沒變才換；換完再排一次計時
    void on_late_presort_done(
        std::vector<PresortJob>& jobs, uint64_t generation, BuildPresortStats stats, double seconds_after_tree);
    // Nocturne（2026-12-14）：樹變動後，拿掉沒有對應資料夾的大資料夾專用清單（資料夾被刪、改名、搬走，或掉到門檻以下）。
    // 跟背景預排同一個計時到了才做（開機那次提早的不做，見 on_presort_timer）。內容不一致不在這裡管，點那個資料夾時會比對
    void purge_stale_folder_playlists();

    void update_all_labels() const;
    void mark_tracks_unsorted() const;
    void update_tree_theme() const;
    void update_tree_colours();
    void update_tooltip_theme() const;
    // Nocturne：深色模式時自己畫「名稱被切掉時滑過去跳出的完整名稱」提示框，顏色跟它蓋住的那一列一樣
    static LRESULT CALLBACK s_tooltip_subclass_proc(
        HWND wnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref);
    void paint_tooltip(HWND tooltip, HDC dc) const;
    void update_edit_theme() const;
    void update_edit_colours() const;
    void update_item_height();
    void on_view_script_change(const char* p_view_before, const char* p_view);

    const GUID& get_extension_guid() const override { return s_extension_guid; }

    void get_name(pfc::string_base& out) const override;
    void get_category(pfc::string_base& out) const override;

    void set_config(stream_reader* p_reader, t_size size, abort_callback& p_abort) override;
    void get_config(stream_writer* p_writer, abort_callback& p_abort) const override;
    void export_config(stream_writer* p_writer, abort_callback& p_abort) const override;
    void import_config(stream_reader* p_reader, t_size p_size, abort_callback& p_abort) override;

    unsigned get_type() const override { return ui_extension::type_panel; }

    // Nocturne：搜尋框那一列由本視窗自己用 Direct2D 一次畫完（背景＋圓角底＋圖示），所以不使用透明背景
    uie::container_window_v3_config get_window_config() override
    {
        return {L"{606E9CDD-45EE-4c3b-9FD5-49381CEBE8AE}", false};
    }

    void on_task_completion(t_uint32 task, t_uint32 code);
    void on_items_added(const pfc::list_base_const_t<metadb_handle_ptr>& p_data) override;
    void on_items_removed(const pfc::list_base_const_t<metadb_handle_ptr>& p_data) override;
    void on_items_modified(const pfc::list_base_const_t<metadb_handle_ptr>& p_data) override;
    void on_items_modified_v2(metadb_handle_list_cref items, metadb_io_callback_v2_data& data) override;
    void on_library_initialized() override;

    LRESULT on_message(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) override;
    LRESULT on_wm_contextmenu(POINT pt);
    std::optional<LRESULT> on_tree_view_wm_notify(LPNMHDR hdr);
    void get_menu_items(ui_extension::menu_hook_t& p_hook) override;

private:
    static LRESULT WINAPI s_tree_hook_proc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp);

    // Nocturne：搜尋框那一列的版面（單位：實體像素，座標相對於本視窗的工作區）
    struct FilterLayout {
        RECT strip{};  // 整列（含外距）
        RECT pill{};   // 圓角底
        RECT edit{};   // 輸入框
        RECT icon{};   // 放大鏡
        RECT clear{};  // 清除鈕的可點範圍
    };
    // 圓角底（與輸入框）實際使用的顏色：設定的搜尋框背景色若與樹狀清單背景色幾乎相同，就調亮（深色）或調暗（淺色）一點，
    // 否則圓角底會融進背景看不出來
    static COLORREF get_filter_fill_colour(COLORREF configured_fill, COLORREF strip_background);
    FilterLayout get_filter_layout(int cx, int cy) const;
    // 搜尋框放在樹的上方還是下方（2026-11-09）：存在 fb2k 共用設定，Columns UI 設定頁「介面」分頁改了當場重排
    static inline bool s_filter_on_top{false};
    static void s_sync_filter_position_setting();
    // 搜尋框圓角底離面板左右邊緣的距離（實際像素）；水平細捲軸的軌道左右端對齊它（見 main_thin_scrollbar.cpp）
    int get_filter_horizontal_margin() const;
    FilterLayout get_filter_layout() const;
    bool filter_has_text() const;
    bool is_over_filter_clear_button(POINT pt) const;
    void invalidate_filter_strip() const;
    void invalidate_filter_clear_button() const;
    void paint_filter_strip(HDC dc);
    void set_filter_clear_hot(bool hot);
    void clear_filter_text();

    LRESULT WINAPI on_tree_hooked_message(HWND wnd, UINT msg, WPARAM wp, LPARAM lp);
    std::optional<LRESULT> on_tree_lbuttondown(HWND wnd, UINT msg, WPARAM wp, LPARAM lp);
    std::optional<LRESULT> on_tree_lbuttonup(HWND wnd, UINT msg, WPARAM wp, LPARAM lp);
    void on_tree_rbuttondown(HWND wnd, UINT msg, WPARAM wp, LPARAM lp);
    std::optional<LRESULT> on_tree_rbuttonup(HWND wnd, UINT msg, WPARAM wp, LPARAM lp);
    void create_autoplaylist(std::span<const node_ptr> nodes) const;

    static inline pfc::ptr_list_t<AlbumListWindow> s_instances;
    static const GUID s_extension_guid;
    static const char* s_class_name;
    static inline wil::unique_hfont s_font;
    static inline wil::unique_hbrush s_filter_background_brush;

    bool do_click_action(ClickAction click_action);
    void collapse_other_nodes(const node_ptr& node) const;
    // Nocturne：展開節點時先暫停樹的重畫、展開完一次畫好（2026-11-18，說明見 main_window_proc.cpp 的 TVN_ITEMEXPANDING）
    void pause_expand_redraw(HTREEITEM item);
    // item：展開完成的節點（只認暫停時那一個）；nullptr＝不管是哪個都恢復（保險訊息用）
    void resume_expand_redraw(HTREEITEM item);
    static constexpr UINT msg_resume_expand_redraw = WM_APP + 0x31;
    void deselect_selected_nodes(const node_ptr& skip = {}) const;
    void delete_all_nodes();
    node_ptr get_node_for_tree_item(HTREEITEM item) const;
    bool manually_select_tree_item(HTREEITEM item, bool selected) const;
    // Note: Does not select `to` (this is handled specially by the calling code)
    void select_range(const node_ptr& from, const node_ptr& to, bool expand) const;
    void autosend();
    // 再單擊已選取的資料夾：重新送一次（見 alp::refresh_autosend_playlist）
    void refresh_autosend();
    // 樹上每個節點是不是「那個資料夾全部的歌」：依資料夾檢視、搜尋框沒字。大資料夾專用清單只在這時候用（見 playlist_utils.h）
    bool shows_whole_folders() const;

    // ---- Nocturne（2026-12-09）：回到正在播放的資料夾 ----
    // 依路徑找節點：path 是從最上層（不含根節點）一路下來的名稱，用「\」接起來。整條都找到時 exact＝true；
    // 中途找不到（資料夾改名、搬走、被搜尋框篩掉）回傳找得到的最深那一層，連第一層都找不到回傳空的
    node_ptr find_node_by_path(std::string_view path, bool& exact) const;
    // 由程式選到某個節點：上層還沒放進畫面的先放、展開，選取它並捲到看得到。不送歌（程式選取時樹本來就不送）
    // also_reveal：另外把這個節點的上層也展開、捲到看得到，但不選它（歌所在的資料夾；兩個放不進同一頁時以它為準）。
    // target 給空的就只展開 also_reveal、不動選取
    void reveal_and_select_node(const node_ptr& target, const node_ptr& also_reveal = {});
    bool go_to_playing_folder();

    void update_shift_start_node();
    void update_selection_holder();

    const std::vector<node_ptr>& get_cleaned_selection();

    // ---- Nocturne：細捲軸（2026-11-08，跟 Columns UI 播放清單同款：平常 4 px、滑鼠靠近變 10 px、不占版面）----
    // 樹狀清單是系統的 SysTreeView32，原生捲軸（垂直、水平各約 17 px）縮不掉也關不掉。做法：把樹視窗做得比面板大一個捲軸的厚度
    // （垂直捲軸可見時多出寬度、水平捲軸可見時多出高度），再用視窗區域（SetWindowRgn）把多出來的部分剪掉，
    // 原生捲軸因此不會顯示、也點不到，樹的可用範圍整個都在面板裡；再自己在樹視窗的右緣（垂直）與下緣（水平）各畫一條細軸，
    // 拖曳、點軌道轉成 WM_VSCROLL／WM_HSCROLL 交給樹處理，滾輪與鍵盤仍由樹原本處理。
    // 水平軸是 11/08 晚補的（使用者在設定裡開了「顯示水平捲軸」，看到還是原生粗軸）。
    // 開關是 fb2k 共用設定 nocturne.thinScrollbar（Columns UI 的設定頁寫入，兩邊讀同一個值，改了馬上切換，實作在 main_thin_scrollbar.cpp）
    enum class ThinAxis { vertical, horizontal };

    struct ThinScrollbarGeometry {
        RECT strip{};        // 浮層範圍（樹工作區座標）
        RECT thumb{};
        // 滑塊實際要畫的粗細（可以有小數）；thumb 的粗細是它四捨五入後的結果，只拿來判斷位置
        float thumb_thickness{};
        int track_start{};   // 軌道沿捲動方向的起點與長度（垂直＝y、水平＝x）
        int track_length{};
        int thumb_length{};
        int range_min{};
        int position_range{};
    };

    // 浮層（獨立的透明子視窗，滑軌畫在上面；說明見 main_thin_scrollbar.cpp）。座標用樹視窗的工作區座標
    struct ThinOverlayState {
        RECT strip{};
        RECT thumb{};
        float thumb_thickness{};
        COLORREF colour{};
        BYTE alpha{};

        bool operator==(const ThinOverlayState& other) const
        {
            return EqualRect(&strip, &other.strip) && EqualRect(&thumb, &other.thumb)
                && thumb_thickness == other.thumb_thickness && colour == other.colour && alpha == other.alpha;
        }
    };

    // 垂直、水平各一份狀態（各自一個浮層視窗）
    struct ThinAxisState {
        bool pointer_near{};
        bool thumb_hot{};
        bool dragging{};
        bool tracking_leave{};
        // 按住軌道空白處時連續翻頁（原生滑軌的行為）
        bool track_holding{};
        int drag_grab{};
        // 滑鼠離開後淡出（2026-11-09；11/24 改 800 ms 等速）：從離開當下的不透明度在 thin_fade_ms 內降到平常的值；
        // 淡出中滑塊的粗細見 thin_thumb_thickness
        bool fading{};
        BYTE fade_from{};
        float fade_from_thickness{};
        ULONGLONG fade_start{};
        // 變粗變亮的淡入（2026-11-25，只有垂直那條用）：從進來當下的樣子在 thin_appear_ms 內變成「靠近」的樣子
        bool appearing{};
        BYTE appear_from{};
        float appear_from_thickness{};
        std::chrono::steady_clock::time_point appear_start{};
        // 上一次更新時是不是「粗的」狀態，用來抓剛變粗的那一刻
        bool was_engaged{};
        // 上一次更新時的目標亮度（滑塊上或滑塊旁邊）；變了就用淡入慢慢過去（2026-11-26，兩條都用）
        BYTE was_target{};
        HWND overlay{};
        bool overlay_shown{};
        ThinOverlayState overlay_state{};
    };

    static inline bool s_thin_scrollbar_enabled{true};
    // 細捲軸平常隱藏（滑鼠移進軌道才出現），直、橫各一個開關（2026-11-09）；跟細捲軸開關一樣存在 fb2k 共用設定，
    // Columns UI 設定頁改了當場切換
    static inline bool s_thin_autohide_vertical{true};
    static inline bool s_thin_autohide_horizontal{true};
    static void s_sync_thin_scrollbar_setting();

    bool m_thin_active{};
    bool m_thin_adjusting{};
    // 樹視窗現在有沒有套視窗區域（剪掉多出來的原生捲軸）
    bool m_thin_clipped{};
    mutable int m_thin_bar_width{};
    mutable int m_thin_bar_height{};
    ThinAxisState m_thin_axes[2]{};
    // 滑鼠在資料夾樹區塊裡（樹、搜尋框那一列、細捲軸，加上正上方 Columns UI 的頂排）：垂直那條維持粗的（2026-11-25）
    bool m_thin_in_panel{};

    ThinAxisState& thin_axis(ThinAxis axis) { return m_thin_axes[static_cast<size_t>(axis)]; }
    const ThinAxisState& thin_axis(ThinAxis axis) const { return m_thin_axes[static_cast<size_t>(axis)]; }

    static LRESULT CALLBACK s_thin_overlay_proc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT on_thin_overlay_message(HWND wnd, UINT msg, WPARAM wp, LPARAM lp);
    void update_thin_overlay();
    void update_thin_overlay(ThinAxis axis);
    BYTE thin_rest_alpha(ThinAxis axis) const;
    double thin_fade_progress(ThinAxis axis) const;
    float thin_thumb_thickness(ThinAxis axis) const;
    bool is_thin_engaged(ThinAxis axis) const;
    double thin_appear_progress(ThinAxis axis) const;
    void begin_thin_appear(ThinAxis axis);
    bool is_pointer_in_thin_panel() const;
    void note_thin_pointer_in_panel();
    void poll_thin_panel_pointer();
    void start_thin_fade(ThinAxis axis);
    void stop_thin_fade(ThinAxis axis);
    void destroy_thin_overlay();
    void repeat_thin_track_page(ThinAxis axis);
    void end_thin_track_hold(ThinAxis axis);

    void apply_thin_scrollbar();
    int get_thin_extra_width() const;
    int get_thin_extra_height() const;
    void apply_thin_clip(int width, int height, bool clip);
    int get_tree_view_height(int cx, int cy) const;
    void sync_thin_scrollbar_layout();
    bool is_thin_axis_scrollable(ThinAxis axis) const;
    std::optional<ThinScrollbarGeometry> get_thin_scrollbar_geometry(ThinAxis axis) const;

    // Nocturne（2026-11-14）：樹的垂直方向「可不可以捲動」變了就通知主視窗（自編版 Columns UI 的側欄頂排據此畫底部細線）。
    // 不管細捲軸開不開都算（關掉時是原生捲軸，一樣是內容超過一頁才出現）
    std::optional<bool> m_last_vertical_scrollable;
    void notify_vertical_scrollable();
    void update_thin_scrollbar_hover(ThinAxis axis, POINT pt);
    void drag_thin_scrollbar_to(ThinAxis axis, POINT pt);
    void end_thin_scrollbar_drag(ThinAxis axis, bool release_capture);
    void clear_thin_state();

    HWND m_wnd_tv{nullptr};
    HWND m_wnd_edit{nullptr};
    // Nocturne：搜尋框清除鈕的狀態與繪圖資源
    bool m_filter_clear_hot{};
    bool m_filter_clear_pressed{};
    bool m_filter_mouse_tracking{};
    uih::d2d::MainThreadD2D1Factory m_filter_d2d_factory;
    wil::com_ptr<ID2D1DCRenderTarget> m_filter_render_target;
    std::optional<cui::colours::helper> m_item_colours;
    wil::unique_htheme m_dd_theme;
    wil::unique_htheme m_tree_view_theme;
    WNDPROC m_treeproc{nullptr};
    bool m_initialised{false};
    bool m_populated{false};
    // Nocturne（2026-11-22）：背景建樹的狀態。世代號每次重建（含同步重建、視窗銷毀）都加一，背景算完時對不上就丟掉結果；
    // 背景建樹期間樹還沒建好，媒體庫的增刪改通知會被 update_tree 跳過，先把那些曲目記下來，套用完再補做
    // （219 實測開機時就會收到；整棵重建要 0.4 秒，只補那幾首幾乎不花時間）
    uint64_t m_tree_build_generation{};
    bool m_background_build_active{false};
    metadb_handle_list_t<pfc::alloc_fast_aggressive> m_background_pending_add;
    metadb_handle_list_t<pfc::alloc_fast_aggressive> m_background_pending_remove;
    // 開機時跟自編版 Columns UI 說「資料夾樹待建／建好了」，它等兩邊（標頭網頁、資料夾樹）都好才淡入主視窗
    bool m_tree_pending_announced{false};
    bool m_tree_ready_announced{false};
    // 背景預排：正在排、排的時候樹又變了（結束後再排一次計時）
    bool m_presort_running{false};
    bool m_presort_again{false};
    // 背景預排的計時（2026-12-16）：視窗建好後第一次排計時還沒用掉（用短的等待）；現在掛著的是那個短的計時
    bool m_presort_first_pending{true};
    bool m_presort_timer_short{false};
    // 開機排序還在跑（2026-12-16）：背景建樹沒等到全曲庫排序就交了樹，那份還沒換上。這段期間計時排序先不排
    // （記 m_presort_again），換完再排。記下是哪一次建樹登記的，那一份回來才清
    bool m_boot_presort_pending{false};
    uint64_t m_boot_presort_generation{};
    bool m_dragging{false};
    bool m_clicked{false};
    std::weak_ptr<Node> m_delayed_click_node;
    bool m_filter{false};
    bool m_timer{false};
    bool m_process_char{true};
    bool m_processing_multiselect{};
    bool m_expand_redraw_paused{};
    HTREEITEM m_expand_redraw_item{};
    POINT m_clickpoint{};
    // 樹上一次左鍵按下（含雙擊）的訊息時間：再單擊已選取的資料夾時，跟上一下相隔不到系統雙擊間隔就不重送
    std::optional<DWORD> m_last_lbutton_time;
    mutable std::optional<alp::SavedScrollPosition> m_saved_scroll_position{};
    pfc::string8 m_view{"by artist/album"};
    node_ptr m_root;
    std::weak_ptr<Node> m_shift_start;
    std::optional<std::vector<node_ptr>> m_cleaned_selection;
    std::unordered_set<node_ptr> m_selection;
    std::vector<std::weak_ptr<Node>> m_tree_children_to_resort;
    std::optional<alp::SavedNodeState> m_node_state;
    std::optional<std::vector<std::weak_ptr<Node>>> m_previous_selection;
    pfc::string m_saved_filter_query;
    search_filter::ptr m_filter_ptr;
    ui_selection_holder::ptr m_selection_holder;
    NodeFormatter m_node_formatter;
    library_manager_v4::ptr m_library_v4;
    library_manager_v3::ptr m_library_v3;
    uih::direct_write::Context::Ptr m_direct_write_context;
    std::optional<uih::D2DDragImageCreator> m_drag_image_creator;
};
