#include "stdafx.h"
#include "playlist_utils.h"

#include <deque>
#include <mutex>
#include <unordered_map>

namespace alp {

namespace {

class TitleformatHookView : public titleformat_hook {
public:
    bool process_field(
        titleformat_text_out* p_out, const char* p_name, size_t p_name_length, bool& p_found_flag) override
    {
        p_found_flag = false;
        if (m_view) {
            if (!stricmp_utf8_ex(p_name, p_name_length, "_view", 5)) {
                p_out->write(titleformat_inputtypes::meta, m_view, pfc_infinite);
                p_found_flag = true;
                return true;
            }
        }
        return false;
    }

    bool process_function(titleformat_text_out* p_out, const char* p_name, size_t p_name_length,
        titleformat_hook_function_params* p_params, bool& p_found_flag) override
    {
        p_found_flag = false;
        return false;
    }

    explicit TitleformatHookView(const char* p_view) : m_view{p_view} {}

private:
    const char* m_view;
};

std::wstring to_lower_wide(const char* utf8)
{
    std::wstring text(pfc::stringcvt::string_wide_from_utf8(utf8 ? utf8 : "").get_ptr());
    if (!text.empty())
        CharLowerBuffW(text.data(), static_cast<DWORD>(text.size()));
    return text;
}

// 設定裡的關鍵字：分號分隔、去掉前後空白、轉小寫（空的略過）
std::vector<std::wstring> read_instrumental_keywords()
{
    const auto store = fb2k::configStore::get();
    const auto custom = store->getConfigBool(hide_instrumental_custom_config_key, hide_instrumental_custom_default);
    const auto all = custom
        ? to_lower_wide(
              store->getConfigString(hide_instrumental_keywords_config_key, hide_instrumental_keywords_default)->c_str())
        : to_lower_wide(hide_instrumental_keywords_default);
    std::vector<std::wstring> keywords;
    size_t start{};
    while (start <= all.size()) {
        auto end = all.find(L';', start);
        if (end == std::wstring::npos)
            end = all.size();
        auto keyword = all.substr(start, end - start);
        const auto first = keyword.find_first_not_of(L" \t");
        const auto last = keyword.find_last_not_of(L" \t");
        if (first != std::wstring::npos)
            keywords.push_back(keyword.substr(first, last - first + 1));
        start = end + 1;
    }
    return keywords;
}

bool contains_any(const char* utf8, const std::vector<std::wstring>& keywords)
{
    if (!utf8 || !*utf8)
        return false;
    const auto text = to_lower_wide(utf8);
    return std::ranges::any_of(
        keywords, [&text](const std::wstring& keyword) { return text.find(keyword) != std::wstring::npos; });
}

// 檔名或歌名含任一個關鍵字就當成伴奏版
bool is_instrumental(const metadb_handle_ptr& track, const std::vector<std::wstring>& keywords)
{
    if (contains_any(pfc::string_filename(track->get_path()).c_str(), keywords))
        return true;

    metadb_info_container::ptr info;
    if (track->get_info_ref(info))
        return contains_any(info->info().meta_get("title", 0), keywords);
    return false;
}

// Nocturne（2026-12-13）：每首是不是伴奏版。每首互不相干，分給多個核心算：219 點 01. 日文歌（5 萬多首）時
// 原本在主執行緒逐首算，第一次約 93 ms、再點約 50 ms。fb2k v2 用 queryMultiParallel_ 一次批次取標籤
// （跟建樹那段同一個做法），沒有 metadb_v2 時各自 get_info_ref。規則跟 is_instrumental 一樣。
// 用 char 不用 bool：vector<bool> 是一個位元一首，多條執行緒同時寫會互相蓋掉
std::vector<char> get_instrumental_flags(const metadb_handle_list& tracks, const std::vector<std::wstring>& keywords)
{
    const size_t count = tracks.get_count();
    std::vector<char> flags(count, 0);

    if (const auto metadb_v2_api = metadb_v2::tryGet(); metadb_v2_api.is_valid()) {
        metadb_v2_api->queryMultiParallel_(tracks, [&](size_t index, const metadb_v2::rec_t& rec) {
            const auto& track = tracks[index];
            flags[index] = contains_any(pfc::string_filename(track->get_path()).c_str(), keywords)
                || (rec.info.is_valid() && contains_any(rec.info->info().meta_get("title", 0), keywords));
        });
    } else {
        concurrency::parallel_for(
            size_t{0}, count, [&](size_t index) { flags[index] = is_instrumental(tracks[index], keywords); });
    }

    return flags;
}

} // namespace

bool is_hide_instrumental_enabled()
{
    return fb2k::configStore::get()->getConfigBool(hide_instrumental_config_key, hide_instrumental_default);
}

void send_tracks_to_playlist(const metadb_handle_list& tracks, bool replace_contents)
{
    auto api = playlist_manager::get();
    const bool select = !!cfg_add_items_select;
    api->activeplaylist_undo_backup();

    if (replace_contents)
        api->activeplaylist_clear();
    else if (select)
        api->activeplaylist_clear_selection();

    api->activeplaylist_add_items(tracks, bit_array_val(select));

    if (select && !replace_contents) {
        const size_t num = api->activeplaylist_get_item_count();
        if (num > 0) {
            api->activeplaylist_set_focus_item(num - 1);
        }
    }
}

namespace {

// Nocturne（2026-11-18）：最近一次送進「目前選取資料夾」的是哪個節點，給標頭判斷使用者點的是哪一層。
// 點「2022 - 7」和點它底下唯一那部動畫，送出的歌一模一樣，標頭只看歌的路徑分不出來，所以由這裡告訴它。
// 值是節點從最上層（不含根節點 All music）一路下來的名稱，用「\」接起來（資料夾結構檢視時就是媒體庫的相對路徑）；
// 一次選了好幾個節點、或是附加到清單時是空字串。標題格式可能在別的執行緒算，所以用 mutex 保護
std::mutex last_autosend_path_mutex;
std::string last_autosend_path;
// 作用中的清單是專用清單時，它標記裡的節點路徑；不是的話是空字串（2026-12-14）。
// 專用清單各有各的節點，不跟主清單共用上面那個值。同一個 mutex 保護
std::string active_folder_playlist_path;

std::string get_node_path(const node_ptr& node)
{
    std::string path;
    auto parents = node->get_parents();     // 由近到遠，最後一個是根節點
    if (!parents.empty())
        parents.pop_back();
    for (auto it = parents.rbegin(); it != parents.rend(); ++it) {
        path += (*it)->get_name();
        path += '\\';
    }
    path += node->get_name();
    return path;
}

void remember_autosend_nodes(const std::vector<node_ptr>& nodes)
{
    auto path = nodes.size() == 1 ? get_node_path(nodes[0]) : std::string{};
    std::scoped_lock lock(last_autosend_path_mutex);
    last_autosend_path = std::move(path);
}

pfc::string8 get_autosend_playlist_name(const char* view)
{
    pfc::string8 playlist_name;
    TitleformatHookView tf_hook{view};
    titleformat_compiler::get()->run(&tf_hook, playlist_name, cfg_autosend_playlist_name);
    return playlist_name;
}

// ---- 大資料夾專用清單（2026-12-14，說明見 playlist_utils.h）----

// 專用清單標記：值是節點路徑。主清單標記：值不重要，有就算。兩個 GUID 跟自編版 Columns UI 的 playlist_tabs.cpp 共用
constexpr GUID folder_playlist_property{0x5b1c6f0e, 0x3a47, 0x4c92, {0x9d, 0x15, 0x6e, 0x2a, 0x80, 0xc4, 0x71, 0xf3}};
constexpr GUID main_playlist_property{0xc8e2a4d7, 0x60b9, 0x4f31, {0xb2, 0x7c, 0x19, 0x5d, 0xe3, 0x0a, 0x46, 0x8e}};
// 名稱裡接在主清單名稱後面的分隔：全形「｜」（標頭的快取 key 用半形「|」切欄位）
constexpr char folder_playlist_separator[] = "\xEF\xBD\x9C";
// 內容不一樣時只補差異；要插入的段數超過這個數（切隱藏伴奏版會散成幾千段）一段一段插比整份換還慢，改成清空再加入
constexpr size_t folder_playlist_max_insert_runs = 50;

bool folder_playlists_enabled()
{
    wchar_t value[2]{};
    return GetEnvironmentVariableW(L"NOCTURNE_TABS_HIDE_FOLDER_LISTS", value, 2) > 0;
}

bool get_folder_playlist_path(size_t playlist, std::string& out)
{
    pfc::array_t<t_uint8> data;
    if (playlist == pfc_infinite
        || !playlist_manager_v2::get()->playlist_get_property(playlist, folder_playlist_property, data))
        return false;
    out.assign(reinterpret_cast<const char*>(data.get_ptr()), data.get_size());
    return !out.empty();
}

size_t find_folder_playlist(std::string_view path)
{
    const auto count = playlist_manager::get()->get_playlist_count();
    std::string candidate;
    for (size_t i{}; i < count; ++i) {
        if (get_folder_playlist_path(i, candidate) && candidate == path)
            return i;
    }
    return pfc_infinite;
}

// 主清單是第幾份，沒有就建一份；順便寫上主清單標記（分頁列靠它知道專用清單作用中時該亮哪一頁）
size_t ensure_main_playlist(const char* view)
{
    const auto index = playlist_manager::get()->find_or_create_playlist(get_autosend_playlist_name(view), pfc_infinite);
    if (index != pfc_infinite) {
        const auto api = playlist_manager_v2::get();
        if (!api->playlist_have_property(index, main_playlist_property)) {
            pfc::array_t<t_uint8> data;
            data.set_size(1);
            data[0] = 1;
            api->playlist_set_property(index, main_playlist_property, data);
        }
    }
    return index;
}

// 這次選取該不該用專用清單。根節點（All music）不算：它的路徑對不回樹上的節點
bool use_folder_playlist(const std::vector<node_ptr>& nodes, bool whole_folders)
{
    return whole_folders && nodes.size() == 1 && nodes[0]->m_level > 0 && !cfg_add_items_use_core_sort
        && nodes[0]->get_num_tracks() >= large_folder_min_tracks && folder_playlists_enabled();
}

void set_active_folder_playlist_path(std::string path)
{
    std::scoped_lock lock(last_autosend_path_mutex);
    active_folder_playlist_path = std::move(path);
}

void update_active_folder_playlist_path(size_t active)
{
    std::string path;
    get_folder_playlist_path(active, path);
    set_active_folder_playlist_path(std::move(path));
}

// 從別的途徑切到專用清單時也要知道（「回到正在播放的資料夾」先切到正在播的那份、fb2k 的 Playlist Manager、
// 分頁列點「目前選取資料夾」）。開機時 fb2k 還原上次作用中的清單不會送這個回呼，另外在 on_init 看一次
class ActiveFolderPlaylistCallback : public playlist_callback_static {
public:
    unsigned get_flags() override { return flag_on_playlist_activate; }
    void on_playlist_activate(t_size, t_size p_new) override { update_active_folder_playlist_path(p_new); }

    void on_items_added(t_size, t_size, const pfc::list_base_const_t<metadb_handle_ptr>&, const bit_array&) override {}
    void on_items_reordered(t_size, const t_size*, t_size) override {}
    void on_items_removing(t_size, const bit_array&, t_size, t_size) override {}
    void on_items_removed(t_size, const bit_array&, t_size, t_size) override {}
    void on_items_selection_change(t_size, const bit_array&, const bit_array&) override {}
    void on_item_focus_change(t_size, t_size, t_size) override {}
    void on_items_modified(t_size, const bit_array&) override {}
    void on_items_modified_fromplayback(t_size, const bit_array&, play_control::t_display_level) override {}
    void on_items_replaced(t_size, const bit_array&, const pfc::list_base_const_t<t_on_items_replaced_entry>&) override
    {
    }
    void on_item_ensure_visible(t_size, t_size) override {}
    void on_playlist_created(t_size, const char*, t_size) override {}
    void on_playlists_reorder(const t_size*, t_size) override {}
    void on_playlists_removing(const bit_array&, t_size, t_size) override {}
    void on_playlists_removed(const bit_array&, t_size, t_size) override {}
    void on_playlist_renamed(t_size, const char*, t_size) override {}
    void on_default_format_changed() override {}
    void on_playback_order_changed(t_size) override {}
    void on_playlist_locked(t_size, bool) override {}
};

service_factory_single_t<ActiveFolderPlaylistCallback> active_folder_playlist_callback;

class ActiveFolderPlaylistInit : public initquit {
public:
    void on_init() override { update_active_folder_playlist_path(playlist_manager::get()->get_active_playlist()); }
};

initquit_factory_t<ActiveFolderPlaylistInit> active_folder_playlist_init;

// Nocturne（2026-12-09）：「回到正在播放的資料夾」用。使用者逛到別的資料夾後，「目前選取資料夾」已經換成別的內容，
// 事後問不到正在播的那首當初是從哪個節點播的，所以每首歌開始播的那一刻記下來。
// 以下兩個值只在主執行緒讀寫（送歌、播放回呼、主選單命令都在主執行緒）
// - last_sent_playlist_name：最近一次把節點送進去的是哪一份清單（用名稱記，清單的編號會因為增刪、拖動而變）
// - playing_origin_path：這首歌開始播時那份清單顯示的節點路徑（格式同 last_autosend_path）；
//   歌不是從那份清單播的、或已經停止時是空字串。fb2k 重開後第一首也沒有（上面的記錄只在記憶體裡）
std::string last_sent_playlist_name;
std::string playing_origin_path;

void remember_sent_playlist(size_t playlist)
{
    last_sent_playlist_name.clear();
    pfc::string8 name;
    if (playlist != pfc_infinite && playlist_manager::get()->playlist_get_name(playlist, name))
        last_sent_playlist_name = name.c_str();
}

void update_playing_origin_path()
{
    playing_origin_path.clear();

    if (!play_control::get()->is_playing())
        return;

    const auto api = playlist_manager::get();
    size_t playlist{};
    size_t item{};
    if (!api->get_playing_item_location(&playlist, &item))
        return;

    // 從專用清單播的：節點就是那份清單標記裡的（2026-12-14）。逛去別的資料夾再回來、fb2k 重開後都還問得到
    if (get_folder_playlist_path(playlist, playing_origin_path))
        return;

    playing_origin_path.clear();

    pfc::string8 name;
    if (!api->playlist_get_name(playlist, name) || last_sent_playlist_name != name.c_str())
        return;

    std::scoped_lock lock(last_autosend_path_mutex);
    playing_origin_path = last_autosend_path;
}

class PlayingOriginCallback : public play_callback_static {
public:
    unsigned get_flags() override { return flag_on_playback_new_track | flag_on_playback_stop; }

    void on_playback_new_track(metadb_handle_ptr) override
    {
        // 核心送這個回呼的當下，「正在播的是哪份清單的第幾項」還沒更新（2026-12-09 在 219 實測：當下問會問不到，
        // 結果永遠沒有記錄）。排到主執行緒的下一輪再看，跟自編版 Columns UI 的下一首卡片同一個做法
        playing_origin_path.clear();
        fb2k::inMainThread([] { update_playing_origin_path(); });
    }

    void on_playback_stop(play_control::t_stop_reason reason) override
    {
        // 換歌時核心也會先送一次「停止」（starting_another），那時不清，接著的 on_playback_new_track 會重記
        if (reason != play_control::stop_reason_starting_another)
            playing_origin_path.clear();
    }

    void on_playback_starting(play_control::t_track_command, bool) override {}
    void on_playback_seek(double) override {}
    void on_playback_pause(bool) override {}
    void on_playback_edited(metadb_handle_ptr) override {}
    void on_playback_dynamic_info(const file_info&) override {}
    void on_playback_dynamic_info_track(const file_info&) override {}
    void on_playback_time(double) override {}
    void on_volume_change(float) override {}
};

play_callback_static_factory_t<PlayingOriginCallback> playing_origin_callback;

// 標題格式欄位 %albumlist_sent_path%：一律存在（沒有節點時是空字串），
// 標頭拿「?」（欄位不存在＝還沒換新版 Album list）跟空字串分辨，舊版就退回原本的判斷。
// 2026-12-14 起是「正在顯示的那份資料夾清單的節點」：作用中的是專用清單就回它自己的節點，不然回最近送進主清單的節點
class AutosendPathFieldProvider : public metadb_display_field_provider {
public:
    t_uint32 get_field_count() override { return 1; }
    void get_field_name(t_uint32 index, pfc::string_base& out) override { out = "albumlist_sent_path"; }
    bool process_field(t_uint32 index, metadb_handle* handle, titleformat_text_out* out) override
    {
        std::string path;
        {
            std::scoped_lock lock(last_autosend_path_mutex);
            path = active_folder_playlist_path.empty() ? last_autosend_path : active_folder_playlist_path;
        }
        out->write(titleformat_inputtypes::meta, path.c_str());
        return true;
    }
};

service_factory_single_t<AutosendPathFieldProvider> autosend_path_field_provider;

} // namespace

void send_nodes_to_playlist(
    const std::vector<node_ptr>& nodes, bool replace_contents, bool create_new, const char* view, bool whole_folders)
{
    // 作用中的是專用清單時，「送到目前清單」會把別的資料夾的歌換進某個大資料夾的專用清單（2026-12-14）：
    // 改送進資料夾清單（主清單，或這個節點自己的專用清單）。附加不改：使用者自己往專用清單加歌，
    // 下次點那個資料夾比對時會改回來，跟主清單一樣
    if (replace_contents && !create_new) {
        std::string path;
        if (get_folder_playlist_path(playlist_manager::get()->get_active_playlist(), path)) {
            send_nodes_to_autosend_playlist(nodes, view, whole_folders, true);
            return;
        }
    }

    const auto tracks = get_node_tracks(nodes);

    if (tracks.tracks().size() == 0)
        return;

    // Nocturne：Enter、雙擊這類「送到目前清單」也會換掉「目前選取資料夾」的內容，一樣記下節點（見 %albumlist_sent_path%）；
    // 附加到清單時清單裡會混著別的節點的歌，記成空的
    remember_autosend_nodes(replace_contents ? nodes : std::vector<node_ptr>{});

    if (create_new) {
        auto node_names = nodes | ranges::views::transform([](auto& node) { return node->get_display_name(); })
            | ranges::views::take(3);
        auto playlist_name = mmh::join<decltype(node_names)&, std::string_view, std::string>(node_names, ", ");

        if (nodes.size() > 3)
            playlist_name += u8", …"_pcc;

        const auto api = playlist_manager::get();
        if (const auto index
            = fbh::as_optional(api->create_playlist(playlist_name.data(), playlist_name.size(), pfc_infinite))) {
            api->set_active_playlist(*index);
            send_tracks_to_playlist(tracks.tracks(), true);
        }
    } else
        send_tracks_to_playlist(tracks.tracks(), replace_contents);

    // 換掉整份內容時記下是哪一份清單（附加時節點路徑本來就記成空的，不用管）
    if (replace_contents)
        remember_sent_playlist(playlist_manager::get()->get_active_playlist());

    if (replace_contents && cfg_play_on_send) {
        playlist_manager::get()->reset_playing_playlist();
        play_control::get()->play_start();
    }
}

namespace {

// 送進自動送出清單的歌（有開「隱藏伴奏版」就先濾掉）；選取的節點沒有歌時回傳 nullopt（照原本的行為什麼都不做）
std::optional<metadb_handle_list> get_autosend_tracks(const std::vector<node_ptr>& nodes)
{
    const auto node_tracks = get_node_tracks(nodes);

    if (node_tracks.tracks().size() == 0)
        return {};

    metadb_handle_list tracks = node_tracks.tracks();
    if (is_hide_instrumental_enabled()) {
        const auto keywords = read_instrumental_keywords();
        if (!keywords.empty()) {
            // 旗標多核心算好，這裡只照原本的順序挑出來
            const auto flags = get_instrumental_flags(tracks, keywords);
            metadb_handle_list kept;
            kept.prealloc(tracks.get_count());
            for (size_t i{}; i < tracks.get_count(); ++i) {
                if (!flags[i])
                    kept.add_item(tracks[i]);
            }
            // 濾完一首都不剩（點的是伴奏版本身、或資料夾裡全是伴奏版）就照常顯示，不要送出空清單（2026-11-25）
            if (kept.get_count() > 0)
                tracks = std::move(kept);
        }
    }
    return tracks;
}

enum class DiffResult {
    unchanged,      // 內容本來就一樣，什麼都沒改
    changed,        // 改好了
    too_scattered,  // 要插入的段數超過上限，什麼都沒改
    failed,         // 改到一半失敗，清單內容不可靠
};

// 把清單內容改成 tracks，只套差異：移除多的、補上少的、順序不同才重排（同一首出現多次照次數配對）。
// old_items 是清單現在的內容。max_insert_runs：要插入的段數超過這個數就不改，回傳 too_scattered
DiffResult apply_tracks_diff(size_t playlist, const metadb_handle_list& old_items, const metadb_handle_list& tracks,
    bool select_added, size_t max_insert_runs)
{
    const auto api = playlist_manager::get();
    const auto old_count = old_items.get_count();
    const auto new_count = tracks.get_count();

    // 大多數時候內容沒變（每次點大資料夾都會比一次）：逐首比過就走，不用建下面的對照表
    if (old_count == new_count) {
        bool same = true;
        for (size_t i{}; i < new_count && same; ++i)
            same = old_items[i] == tracks[i];
        if (same)
            return DiffResult::unchanged;
    }

    // 1. 要移除的：舊清單裡、新清單沒有的
    std::unordered_map<const metadb_handle*, size_t> wanted;
    for (size_t i{}; i < new_count; ++i)
        ++wanted[tracks[i].get_ptr()];

    std::unordered_map<const metadb_handle*, size_t> kept;
    pfc::bit_array_bittable remove_mask(old_count);
    size_t remove_count{};
    for (size_t i{}; i < old_count; ++i) {
        const auto it = wanted.find(old_items[i].get_ptr());
        if (it != wanted.end() && it->second > 0) {
            --it->second;
            ++kept[old_items[i].get_ptr()];
        } else {
            remove_mask.set(i, true);
            ++remove_count;
        }
    }

    // 2. 要補上的：新清單裡、舊清單沒有的，連續的一段算一次（start＝它在新清單裡的位置）
    struct Run {
        size_t start{};
        size_t count{};
    };
    std::vector<Run> runs;
    for (size_t k{}; k < new_count;) {
        const auto it = kept.find(tracks[k].get_ptr());
        if (it != kept.end() && it->second > 0) {
            --it->second;
            ++k;
            continue;
        }

        const auto run_start = k;
        while (k < new_count) {
            const auto run_it = kept.find(tracks[k].get_ptr());
            if (run_it != kept.end() && run_it->second > 0)
                break;
            ++k;
        }
        runs.push_back({run_start, k - run_start});
    }

    if (runs.size() > max_insert_runs)
        return DiffResult::too_scattered;

    api->playlist_undo_backup(playlist);

    if (remove_count > 0 && !api->playlist_remove_items(playlist, remove_mask))
        return DiffResult::failed;

    // 留下來的歌如果順序跟新清單一樣，每一段插在它在新清單裡的位置，插完就是新清單；不一樣的話第 3 步再重排
    size_t current_count = old_count - remove_count;
    for (const auto& run : runs) {
        metadb_handle_list items;
        items.prealloc(run.count);
        for (size_t i{}; i < run.count; ++i)
            items.add_item(tracks[run.start + i]);

        const auto position = std::min(run.start, current_count);
        if (api->playlist_insert_items(playlist, position, items, bit_array_val(select_added)) == pfc_infinite)
            return DiffResult::failed;
        current_count += run.count;
    }

    // 3. 重排：順序跟新清單不一樣（例如改了標籤、排序變了）
    metadb_handle_list current;
    api->playlist_get_all_items(playlist, current);

    if (current.get_count() != new_count)
        return DiffResult::failed;

    bool same_order = true;
    for (size_t i{}; i < new_count && same_order; ++i)
        same_order = current[i] == tracks[i];

    if (!same_order) {
        std::unordered_map<const metadb_handle*, std::deque<size_t>> positions;
        for (size_t i{}; i < new_count; ++i)
            positions[current[i].get_ptr()].push_back(i);

        // order[新位置]＝目前的位置
        std::vector<size_t> order(new_count);
        for (size_t k{}; k < new_count; ++k) {
            auto& queue = positions[tracks[k].get_ptr()];
            if (queue.empty())
                return DiffResult::failed;
            order[k] = queue.front();
            queue.pop_front();
        }

        api->playlist_reorder_items(playlist, order.data(), new_count);
    }

    return DiffResult::changed;
}

// 點大資料夾：切到它的專用清單，沒有就建一份，內容跟樹上的不一樣才改
void show_folder_playlist(
    const node_ptr& node, const metadb_handle_list& tracks, const char* view, bool b_play, bool activate)
{
    const auto api = playlist_manager::get();
    const auto path = get_node_path(node);
    const bool select = cfg_add_items_select != 0;

    auto name = get_autosend_playlist_name(view);
    name += folder_playlist_separator;
    name += path.c_str();

    // 分頁列亮的是主清單那一頁，主清單要在（使用者把那個分頁移除過的話，這裡建回來）
    if (activate)
        ensure_main_playlist(view);

    auto playlist = find_folder_playlist(path);
    const bool create = playlist == pfc_infinite;

    if (create) {
        // 設定改了重送（不切換）時還沒有這份：不建，下次點的時候再建。
        // 清單要建好馬上切過去，分頁列才會在同一輪把它那一頁拿掉（建立的當下還沒有標記，分頁列會先當成一般清單）
        if (!activate)
            return;

        playlist = api->create_playlist(name, name.get_length(), pfc_infinite);
        if (playlist == pfc_infinite)
            return;

        pfc::array_t<t_uint8> data;
        data.set_data_fromptr(reinterpret_cast<const t_uint8*>(path.data()), path.size());
        playlist_manager_v2::get()->playlist_set_property(playlist, folder_playlist_property, data);
    } else {
        pfc::string8 current_name;
        if (api->playlist_get_name(playlist, current_name) && strcmp(current_name.c_str(), name.c_str()) != 0)
            api->playlist_rename(playlist, name, name.get_length());

        metadb_handle_list old_items;
        api->playlist_get_all_items(playlist, old_items);
        const auto result = apply_tracks_diff(playlist, old_items, tracks, select, folder_playlist_max_insert_runs);

        if (result == DiffResult::too_scattered || result == DiffResult::failed) {
            api->playlist_undo_backup(playlist);
            api->playlist_clear(playlist);
            api->playlist_add_items(playlist, tracks, bit_array_val(select));
        }
    }

    if (activate) {
        // 先記下節點再切：標頭收到切換事件時讀得到這份清單的節點
        set_active_folder_playlist_path(path);
        api->set_active_playlist(playlist);

        if (create) {
            // 新建的那一次：切過去之後才放歌，跟主清單「作用中的空清單一次加進整批」同一個流程
            // （Columns UI 的清單加完立刻畫）
            api->playlist_add_items(playlist, tracks, bit_array_val(select));
        } else {
            // 看起來要跟剛送進主清單一樣（2026-12-14 使用者選的）：沒有焦點、選取照「加入時選取」的設定、捲到最上面
            // （Columns UI 的清單每份各記捲動位置，切過去會還原成上次離開時的位置）。
            // 正在從這份清單播歌時不動焦點和選取，只捲到最上面。等切過去之後才改：清單不是作用中時改焦點，
            // Columns UI 的清單會拿那個位置去重畫正在顯示的另一份
            size_t playing_playlist{};
            size_t playing_item{};
            const auto playing_here
                = api->get_playing_item_location(&playing_playlist, &playing_item) && playing_playlist == playlist;

            if (!playing_here) {
                const auto count = api->playlist_get_item_count(playlist);
                pfc::bit_array_bittable selection(count);
                api->playlist_get_selection_mask(playlist, selection);
                bool as_sent = true;
                for (size_t i{}; i < count && as_sent; ++i)
                    as_sent = selection.get(i) == select;

                if (!as_sent)
                    api->playlist_set_selection(playlist, bit_array_true(), bit_array_val(select));

                if (api->playlist_get_focus_item(playlist) != pfc_infinite)
                    api->playlist_set_focus_item(playlist, pfc_infinite);
            }

            api->playlist_ensure_visible(playlist, 0);
        }
    }

    if (b_play && cfg_play_on_send) {
        api->reset_playing_playlist();
        play_control::get()->play_start();
    }
}

} // namespace

void send_nodes_to_autosend_playlist(
    const std::vector<node_ptr>& nodes, const char* view, bool whole_folders, bool b_play, bool activate)
{
    const auto tracks_opt = get_autosend_tracks(nodes);

    if (!tracks_opt)
        return;

    const auto& tracks = *tracks_opt;

    if (use_folder_playlist(nodes, whole_folders)) {
        show_folder_playlist(nodes[0], tracks, view, b_play, activate);
        return;
    }

    remember_autosend_nodes(nodes);      // 先記下來再改清單：標頭收到清單變動事件時讀得到這次的節點
    const auto api = playlist_manager::get();
    const auto index = ensure_main_playlist(view);
    remember_sent_playlist(index);

    api->playlist_undo_backup(index);
    api->playlist_clear(index);
    api->playlist_add_items(index, tracks, bit_array_val(cfg_add_items_select != 0));

    if (activate) {
        const auto was_active = api->get_active_playlist() == index;
        api->set_active_playlist(index);

        // 從專用清單（或別的分頁）切回主清單：Columns UI 的清單會還原主清單上次離開時的捲動位置，
        // 那是上一個資料夾的，所以捲回最上面。主清單本來就作用中時清空再加入自己會回到最上面
        if (!was_active && index != pfc_infinite)
            api->playlist_ensure_visible(index, 0);
    }

    if (b_play && cfg_play_on_send) {
        api->reset_playing_playlist();
        play_control::get()->play_start();
    }
}

void refresh_autosend_playlist(const std::vector<node_ptr>& nodes, const char* view, bool whole_folders)
{
    const auto tracks_opt = get_autosend_tracks(nodes);

    if (!tracks_opt)
        return;

    const auto& tracks = *tracks_opt;
    const auto new_count = tracks.get_count();
    const auto api = playlist_manager::get();

    // 大資料夾對它的專用清單補差異；還沒有那一份就當成一般的點（建立、切過去）
    const bool dedicated = use_folder_playlist(nodes, whole_folders);
    std::string dedicated_path;
    size_t playlist{};

    if (dedicated) {
        dedicated_path = get_node_path(nodes[0]);
        playlist = find_folder_playlist(dedicated_path);

        if (playlist == pfc_infinite) {
            show_folder_playlist(nodes[0], tracks, view, false, true);
            return;
        }
    } else {
        remember_autosend_nodes(nodes);
        playlist = ensure_main_playlist(view);

        if (playlist == pfc_infinite)
            return;

        remember_sent_playlist(playlist);
    }

    metadb_handle_list old_items;
    api->playlist_get_all_items(playlist, old_items);
    const auto old_count = old_items.get_count();

    // 原本焦點在哪首（重送完放回同一首）、原本是不是整份全選（剛送進來沒點過歌的樣子；補進來的歌跟著選取）
    metadb_handle_ptr focus_track;
    if (const auto focus = api->playlist_get_focus_item(playlist); focus < old_count)
        focus_track = old_items[focus];

    bool all_selected = old_count > 0;
    if (all_selected) {
        pfc::bit_array_bittable old_selection(old_count);
        api->playlist_get_selection_mask(playlist, old_selection);
        for (size_t i{}; i < old_count && all_selected; ++i)
            all_selected = old_selection.get(i);
    }
    const bool select_added = all_selected && cfg_add_items_select != 0;

    // 1～3. 移除多的、補上少的、順序不同才重排（見 apply_tracks_diff；這裡不限段數，一律不清空）
    const auto result = apply_tracks_diff(playlist, old_items, tracks, select_added, pfc_infinite);

    if (result == DiffResult::failed)
        return;

    // 4. 完全沒變：標頭等的是清單變動事件，沒事件就不會重新整理（改過標籤、補過封面時標題與資訊列不會更新）。
    //    把最後一首拿掉再原地放回去，送出跟一般送歌一樣的「移除＋加入」事件（219 實測：原地換成同一首歌核心不發事件）。
    //    避開正在播的那一項（拿掉的話核心就不再認得正在播的是清單裡第幾項）；選取狀態照原本的放回去
    if (result == DiffResult::unchanged) {
        size_t playing_playlist{};
        size_t playing_item{};
        const auto playing_here = api->get_playing_item_location(&playing_playlist, &playing_item)
            && playing_playlist == playlist;
        size_t nudge_index = new_count - 1;
        if (playing_here && playing_item == nudge_index)
            nudge_index = new_count > 1 ? nudge_index - 1 : pfc_infinite;

        if (nudge_index != pfc_infinite) {
            const auto was_selected = api->playlist_is_item_selected(playlist, nudge_index);
            if (api->playlist_remove_items(playlist, bit_array_one(nudge_index))) {
                metadb_handle_list nudge;
                nudge.add_item(tracks[nudge_index]);
                api->playlist_insert_items(playlist, nudge_index, nudge, bit_array_val(was_selected));
            }
        }
    }

    // 5. 焦點放回原本那首（那首被移掉了就留著核心給的位置）
    if (focus_track.is_valid()) {
        const auto focus_index = tracks.find_item(focus_track);
        if (focus_index != pfc_infinite && api->playlist_get_focus_item(playlist) != focus_index)
            api->playlist_set_focus_item(playlist, focus_index);
    }

    // 6. 正在看的是另一份資料夾清單（從別的途徑切過去的）：切到這個節點該在的那一份
    if (api->get_active_playlist() != playlist) {
        if (dedicated)
            set_active_folder_playlist_path(dedicated_path);
        api->set_active_playlist(playlist);
    }
}

bool is_folder_playlist(size_t playlist, const char* view)
{
    if (playlist == pfc_infinite)
        return false;

    std::string path;
    return get_folder_playlist_path(playlist, path)
        || playlist_manager::get()->find_playlist(get_autosend_playlist_name(view), pfc_infinite) == playlist;
}

bool is_autosend_playlist_active(const char* view)
{
    return is_folder_playlist(playlist_manager::get()->get_active_playlist(), view);
}

size_t find_playlist_for_nodes(const std::vector<node_ptr>& nodes, const char* view, bool whole_folders)
{
    if (use_folder_playlist(nodes, whole_folders))
        return find_folder_playlist(get_node_path(nodes[0]));

    return playlist_manager::get()->find_playlist(get_autosend_playlist_name(view), pfc_infinite);
}

void purge_folder_playlists(const char* view, const std::function<bool(const std::string&)>& keep)
{
    const auto api = playlist_manager::get();
    const auto count = api->get_playlist_count();
    const auto active = api->get_active_playlist();
    const auto playing = api->get_playing_playlist();
    const auto enabled = folder_playlists_enabled();

    pfc::bit_array_bittable mask(count);
    size_t removed{};
    std::string path;

    for (size_t i{}; i < count; ++i) {
        if (i == active || i == playing || !get_folder_playlist_path(i, path))
            continue;

        if (enabled && keep(path))
            continue;

        mask.set(i, true);
        ++removed;
    }

    if (removed == 0)
        return;

    api->remove_playlists(mask);

    // History 裡名稱是專用清單開頭的那幾筆（不清的話，每拿掉一份就多一筆 5 萬首的記錄，也會被使用者還原成一般清單）
    auto prefix = get_autosend_playlist_name(view);
    prefix += folder_playlist_separator;

    const auto recycler = playlist_manager_v3::get();
    const auto recycler_count = recycler->recycler_get_count();
    pfc::bit_array_bittable purge_mask(recycler_count);
    bool purge{};
    pfc::string8 name;

    for (size_t i{}; i < recycler_count; ++i) {
        recycler->recycler_get_name(i, name);
        if (strncmp(name.c_str(), prefix.c_str(), prefix.get_length()) == 0) {
            purge_mask.set(i, true);
            purge = true;
        }
    }

    if (purge)
        recycler->recycler_purge(purge_mask);

    console::print("Album list panel: removed ", removed, " folder playlists that no longer match a large folder");
}

std::string get_playing_origin_path()
{
    return playing_origin_path;
}
} // namespace alp
