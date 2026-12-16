#include "stdafx.h"

#include <condition_variable>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "tree_view_populator.h"
#include "utils.h"

#include "main_tree_builder.h"

namespace {

constexpr auto all_music_node_label = "\u200bAll music"sv;

template <typename String>
const char* c_str(String& string)
{
    return string.c_str();
}

template <>
const char* c_str(const char* const& string)
{
    return string;
}

} // namespace

namespace alp {

void unescape_vertical_bar(std::string_view text, std::string& result)
{
    return utils::replace_substring(text, alp::vertical_bar_replacement, alp::vertical_bar, result);
}

std::string unescape_vertical_bar(std::string_view text)
{
    return utils::replace_substring(text, alp::vertical_bar_replacement, alp::vertical_bar);
}

} // namespace alp

struct process_bydir_entry {
    metadb_handle* m_track{};
    std::string_view m_path;

    process_bydir_entry() {}

    process_bydir_entry(metadb_handle* m_track, std::string_view m_path) : m_track(m_track), m_path(std::move(m_path))
    {
    }

    const std::vector<std::string_view>& segments() const
    {
        if (!m_segments) {
            m_segments = ranges::views::split_when(m_path, [](char c) {
                return "\\|/"sv.find(c) != std::string_view::npos;
            }) | ranges::views::transform([](auto&& range) {
                return std::string_view(&*range.begin(), std::ranges::distance(range));
            }) | ranges::to<std::vector>;
        }

        return *m_segments;
    }

    static int s_compare_segment(std::string_view p_path1, std::string_view p_path2)
    {
        return metadb::path_compare_ex(p_path1.data(), p_path1.size(), p_path2.data(), p_path2.size());
    }

    static int s_compare(const process_bydir_entry& p_item1, const process_bydir_entry& p_item2)
    {
        return metadb::path_compare_ex(
            p_item1.m_path.data(), p_item1.m_path.size(), p_item2.m_path.data(), p_item2.m_path.size());
    }

    enum {
        is_bydir = true
    };

private:
    mutable std::optional<std::vector<std::string_view>> m_segments;
};

struct process_byformat_entry {
    metadb_handle* m_track{};
    std::string m_path;

    process_byformat_entry() {}

    process_byformat_entry(metadb_handle* m_track, std::string m_path) : m_track(m_track), m_path(std::move(m_path)) {}

    process_byformat_entry(const process_byformat_entry& other) : m_track(other.m_track), m_path(other.m_path)
    {
        assert(!other.m_segments);
    }

    process_byformat_entry(process_byformat_entry&& other) noexcept
        : m_track(other.m_track)
        , m_path(std::move(other.m_path))
    {
        assert(!other.m_segments);
    }

    process_byformat_entry& operator=(const process_byformat_entry& other)
    {
        if (this == &other)
            return *this;

        assert(!other.m_segments);
        m_track = other.m_track;
        m_path = other.m_path;
        return *this;
    }

    process_byformat_entry& operator=(process_byformat_entry&& other) noexcept
    {
        if (this == &other)
            return *this;

        assert(!other.m_segments);
        m_track = other.m_track;
        m_path = std::move(other.m_path);
        return *this;
    }

    const std::vector<std::string_view>& segments() const
    {
        if (!m_segments) {
            m_segments = m_path | std::views::split(alp::vertical_bar)
                | std::views::transform([](auto&& range) { return std::string_view(range.data(), range.size()); })
                | ranges::to<std::vector>;
        }

        return *m_segments;
    }

    static int s_compare_segment(std::string_view p_path1, std::string_view p_path2)
    {
        return stricmp_utf8_ex(p_path1.data(), p_path1.size(), p_path2.data(), p_path2.size());
    }

    static int s_compare(const process_byformat_entry& p_item1, const process_byformat_entry& p_item2)
    {
        return stricmp_utf8(c_str(p_item1.m_path), c_str(p_item2.m_path));
    }

    enum {
        is_bydir = false
    };

private:
    mutable std::optional<std::vector<std::string_view>> m_segments;
};

template <typename t_entry>
class ProcessEntryListWrapper : public pfc::list_base_const_t<metadb_handle_ptr> {
public:
    explicit ProcessEntryListWrapper(std::span<const t_entry> items) : m_items(items) {}

    size_t get_count() const override { return m_items.size(); }

    void get_item_ex(metadb_handle_ptr& p_out, size_t n) const override { p_out = m_items[n].m_track; }

private:
    std::span<const t_entry> m_items;
};

template <typename t_entry>
static void process_level_recur_t(std::span<const t_entry> items, node_ptr p_parent, bool b_add_only, size_t level = 0)
{
    p_parent->set_bydir(t_entry::is_bydir);
    p_parent->set_data(ProcessEntryListWrapper<t_entry>(items), !b_add_only);

    assert(items.size() > 0);

    auto chunks = items | ranges::views::filter([level](const auto& item) { return level < item.segments().size(); })
        | ranges::views::chunk_by([level](const auto& left, const auto& right) {
              return t_entry::s_compare_segment(left.segments()[level], right.segments()[level]) == 0;
          });

    bool added_child{};

    for (auto&& chunk : chunks) {
        const auto segment = chunk.front().segments()[level];

        bool b_new{};
        const auto next_parent = p_parent->find_or_add_child(alp::unescape_vertical_bar(segment), !b_add_only, b_new);
        process_level_recur_t<t_entry>({&chunk.front(), gsl::narrow_cast<size_t>(ranges::distance(chunk))}, next_parent,
            b_add_only || b_new, level + 1);

        // Nocturne（2026-12-13）：增量更新（fb2k 開著時加檔）新建的節點，底下的子節點是照路徑順序直接接上的，
        // 整個排一次（名稱排序＋OP／ED 交錯排），跟整棵重建時一樣。它還沒有樹項目，之後照這個順序插入
        if (b_new && !b_add_only) {
            next_parent->sort_children();
            added_child = true;
        }
    }

    // 這一層多了子節點：照整棵重建時的規則重排，樹上原有的項目之後跟著重排
    if (added_child)
        p_parent->reorder_children_after_change();
}

namespace alp {

Branches get_branches(std::string_view text)
{
    Branches branches;

    // compute segments and branch count
    size_t pos{};
    while (pos < text.size()) {
        // begin choice
        if (text[pos] == branch_marker) {
            pos++;

            const auto segment_first_choice = branches.choices.size();

            auto choice_start = pos;

            while (pos < text.size() && text[pos] != branch_marker) {
                if (text[pos] == branch_delimiter) {
                    branches.choices.emplace_back(choice_start, pos);
                    ++pos;
                    choice_start = pos;
                } else
                    ++pos;
            }

            branches.choices.emplace_back(choice_start, pos);

            if (pos < text.size() && text[pos] == branch_marker)
                ++pos;

            branches.segments.emplace_back(segment_first_choice, branches.choices.size(), segment_first_choice);
            branches.branch_count *= branches.choices.size() - segment_first_choice;
        } else {
            const auto segment_first_choice = branches.choices.size();
            const auto choice_start = pos;

            while (pos < text.size() && text[pos] != branch_marker)
                ++pos;

            branches.choices.emplace_back(choice_start, pos);
            branches.segments.emplace_back(segment_first_choice, branches.choices.size(), segment_first_choice);
        }
    }

    return branches;
}

} // namespace alp

template <typename List>
size_t process_byformat_add_branches(metadb_handle* handle, std::string text, List& entries)
{
    const char* p_text = text.data();

    if (text.find(alp::branch_marker) == std::string::npos) {
        entries.push_back({handle, std::move(text)});
        return 1;
    }

    auto branches = alp::get_branches(text);

    // assemble branches
    for (size_t branch_index{0}; branch_index < branches.branch_count; branch_index++) {
        std::string buffer;

        for (const auto& segment : branches.segments) {
            const auto& choice = branches.choices[segment.m_current_choice];
            buffer.append(&p_text[choice.m_start], choice.m_end - choice.m_start);
        }

        entries.push_back({handle, std::move(buffer)});

        for (auto& segment : branches.segments | std::views::reverse) {
            segment.m_current_choice++;

            if (segment.m_current_choice < segment.m_choices_end)
                break;

            segment.m_current_choice = segment.m_choices_begin;
        }
    }

    return branches.branch_count;
}

namespace alp {
void build_tree_nodes(node_ptr& root, AlbumListWindow* window, metadb_handle_list_t<pfc::alloc_fast_aggressive>& tracks,
    bool bydir, const char* hierarchy, bool preserve_existing);
} // namespace alp

void AlbumListWindow::build_nodes(metadb_handle_list_t<pfc::alloc_fast_aggressive>& tracks, bool preserve_existing)
{
    m_filter_ptr.release();

    pfc::string8 pattern;

    if (m_wnd_edit)
        uGetWindowText(m_wnd_edit, pattern);

    if (m_wnd_edit && !pattern.is_empty()) {
        const auto callback
            = [p_this = service_ptr_t<AlbumListWindow>{this}](auto&& code) { p_this->on_task_completion(0, code); };
        const auto completion_notify_ptr = fb2k::makeCompletionNotify(callback);

        try {
            m_filter_ptr
                = static_api_ptr_t<search_filter_manager_v2>()->create_ex(pattern, completion_notify_ptr, NULL);

            pfc::array_t<bool> mask;
            mask.set_count(tracks.get_count());
            m_filter_ptr->test_multi(tracks, mask.get_ptr());
            tracks.remove_mask(pfc::bit_array_not(pfc::bit_array_table(mask.get_ptr(), mask.get_count())));
        } catch (const pfc::exception&) {
        }
    }

    alp::build_tree_nodes(m_root, this, tracks, is_bydir(), get_hierarchy(), preserve_existing);
}

namespace alp {

// Nocturne（2026-11-22）：建樹的計算部分從 build_nodes 抽出來，主執行緒與背景執行緒共用。
// 這裡不碰視窗：要用到的設定（是否依資料夾、階層格式）由呼叫端先在主執行緒讀好傳進來。
// window 只存進節點（節點之後在主執行緒顯示、排序時才用到）
void build_tree_nodes(node_ptr& root, AlbumListWindow* window, metadb_handle_list_t<pfc::alloc_fast_aggressive>& tracks,
    bool bydir, const char* hierarchy, bool preserve_existing)
{
    if (bydir) {
        const size_t count = tracks.get_count();

        if (count > 0) {
            const auto api = library_manager::get();
            pfc::list_t<process_bydir_entry> entries;
            entries.set_size(count);
            pfc::array_t<pfc::string8> strings;
            strings.set_size(count);

            // fb2k v2 起 get_relative_path 可以在任何執行緒呼叫（SDK library_manager.h），每首互不相干，分給多個核心做
            concurrency::parallel_for(size_t{0}, count, [&](size_t n) {
                api->get_relative_path(tracks[n], strings[n]);
                entries[n].m_path = {strings[n], strings[n].length()};
                entries[n].m_track = tracks[n].get_ptr();
            });

            // Nocturne（2026-12-16）：照路徑排全部曲目改用多核心。這是建樹裡最久的一段（219 量過單執行緒 300～342 ms）；
            // 比的是 metadb::path_compare_ex，只比兩個字串、不碰共用的東西。同路徑（cue 的分軌）誰先誰後本來就不影響樹，
            // 節點的曲目送進清單前會另外照 %path_sort% 排
            mmh::single_reordering_sort(entries, process_bydir_entry::s_compare, false, false, true);

            // Nocturne（2026-12-16）：每首的路徑先切成一段一段，分給多個核心做。原本是遞迴建節點用到才切，在單執行緒上。
            // 每首只切自己的路徑，切出來的指向 strings 裡的字串，互不相干。排完序才切：配記憶體的順序跟遞迴走的順序一樣
            concurrency::parallel_for(size_t{0}, count, [&](size_t n) { entries[n].segments(); });

            if (!preserve_existing || !root)
                root = std::make_shared<Node>(std::string{all_music_node_label}, window, 0);

            process_level_recur_t<process_bydir_entry>({entries.get_ptr(), count}, root, !preserve_existing);
        }
    } else {
        const size_t count{tracks.get_count()};

        if (count > 0) {
            service_ptr_t<titleformat_object> script;
            titleformat_compiler::get()->compile_safe(script, hierarchy);
            concurrency::concurrent_vector<process_byformat_entry> entries;

            const auto metadb_v2_api = metadb_v2::tryGet();

            if (metadb_v2_api.is_valid()) {
                metadb_v2_api->queryMultiParallel_(
                    tracks, [&tracks, &script, &entries](size_t index, const metadb_v2::rec_t& rec) {
                        if (!rec.info.is_valid())
                            return;

                        metadb_handle_v2::ptr track;
                        track &= tracks[index];
                        const playable_location& location = track->get_location();

                        MetaBranchTitleformatHook tf_hook_file_info(location, &rec.info->info());
                        alp::VerticalBarTitleformatTextFilter tf_hook_text_filter;
                        std::string formatted_title;
                        mmh::StringAdaptor interop_title(formatted_title);
                        track->formatTitle_v2(rec, &tf_hook_file_info, interop_title, script, &tf_hook_text_filter);
                        process_byformat_add_branches(track.get_ptr(), std::move(formatted_title), entries);
                    });
            } else {
                concurrency::parallel_for(size_t{0}, count, [&tracks, &script, &entries](size_t n) {
                    metadb_info_container::ptr info_ptr;

                    if (!tracks[n]->get_info_ref(info_ptr))
                        return;

                    const playable_location& location = tracks[n]->get_location();
                    MetaBranchTitleformatHook tf_hook_file_info(location, &info_ptr->info());
                    alp::VerticalBarTitleformatTextFilter tf_hook_text_filter;
                    std::string formatted_title;
                    mmh::StringAdaptor interop_title(formatted_title);
                    tracks[n]->format_title(&tf_hook_file_info, interop_title, script, &tf_hook_text_filter);
                    process_byformat_add_branches(tracks[n].get_ptr(), std::move(formatted_title), entries);
                });
            }

            const size_t size = entries.size();

            pfc::list_t<process_byformat_entry> entries_sorted;
            entries_sorted.set_size(size);
            for (size_t i{0}; i < size; ++i)
                entries_sorted[i] = std::move(entries[i]);

            mmh::Permutation perm(size);
            mmh::sort_get_permutation(entries_sorted, perm, process_byformat_entry::s_compare, false, false, true);
            mmh::destructive_reorder(entries_sorted, perm);

            if (!preserve_existing || !root)
                root = std::make_shared<Node>(std::string{all_music_node_label}, window, 0);
            process_level_recur_t<process_byformat_entry>({entries_sorted.get_ptr(), size}, root, !preserve_existing);
        }
    }
    if (!preserve_existing && root) {
        root->sort_children();
    }
}

// Nocturne（2026-12-16）：開機背景建樹時，全曲庫已經照大資料夾的排法（Node::s_sort_tracks_by_path）排好一份，
// 各大資料夾照這份的先後挑出自己的歌換上，不用每一層各自從頭排（一層包一層，同一首會被排好幾遍）。
// 挑出來的跟各自排的一樣：%path_sort% 的比法不看別首；OP／ED 交錯只在同一個目錄連在一起的那段裡換位置，
// 而資料夾節點一定包含整個目錄。
// 挑哪些節點跟 start_presort 同一套規則
std::vector<node_ptr> collect_large_folders(const node_ptr& root, bool show_root_node)
{
    std::vector<node_ptr> nodes;
    // 子節點的首數不會比上層多，上層不到門檻就不用往下找；根節點沒顯示時點不到，不用排
    std::function<void(const node_ptr&)> collect = [&](const node_ptr& node) {
        if (node->get_num_tracks() < large_folder_min_tracks)
            return;

        const bool shown = node->m_level > 0 || show_root_node;
        if (shown && !node->is_tracks_sorted())
            nodes.push_back(node);

        for (const auto& child : node->get_children())
            collect(child);
    };
    collect(root);
    return nodes;
}

// 照排好的全曲庫的先後，挑出每份曲目清單自己的歌，放進 picked（跟 lists 一一對應）。
// 首數對不上（例如同一首出現兩次）的那份 complete 是 0，不要換上，留給計時排序
void pick_from_sorted_library(const metadb_handle_list& sorted_library,
    const std::vector<const metadb_handle_list*>& lists, std::vector<metadb_handle_list>& picked,
    std::vector<uint8_t>& complete)
{
    picked.assign(lists.size(), {});
    complete.assign(lists.size(), 0);
    if (lists.empty())
        return;

    // 每首在排好的全曲庫裡排第幾
    const size_t count = sorted_library.get_count();
    std::unordered_map<const metadb_handle*, uint32_t> rank;
    rank.reserve(count);
    for (size_t index{0}; index < count; ++index)
        rank.emplace(sorted_library[index].get_ptr(), gsl::narrow_cast<uint32_t>(index));

    // 資料夾之間互不相干，分給多個核心同時挑：把自己的歌在全曲庫的名次標起來，再照名次順序收回來
    concurrency::parallel_for(size_t{0}, lists.size(), [&](size_t list_index) {
        const auto& tracks = *lists[list_index];
        const size_t list_count = tracks.get_count();
        std::vector<uint8_t> present(count);

        for (size_t index{0}; index < list_count; ++index) {
            const auto iter = rank.find(tracks[index].get_ptr());
            if (iter == rank.end())
                return;
            present[iter->second] = 1;
        }

        auto& out = picked[list_index];
        out.prealloc(list_count);
        for (size_t position{0}; position < count; ++position)
            if (present[position])
                out.add_item(sorted_library[position]);

        complete[list_index] = out.get_count() == list_count;
    });
}

// 只能在樹交給主執行緒之前呼叫（直接改節點的曲目）。回傳換上了幾個
size_t adopt_large_folders_from_sorted_library(
    const node_ptr& root, const metadb_handle_list& sorted_library, bool show_root_node)
{
    const auto nodes = collect_large_folders(root, show_root_node);
    if (nodes.empty())
        return 0;

    std::vector<const metadb_handle_list*> lists;
    lists.reserve(nodes.size());
    for (const auto& node : nodes)
        lists.push_back(&node->get_tracks());

    std::vector<metadb_handle_list> picked;
    std::vector<uint8_t> complete;
    pick_from_sorted_library(sorted_library, lists, picked, complete);

    size_t adopted{};
    for (size_t node_index{0}; node_index < nodes.size(); ++node_index) {
        const auto& node = nodes[node_index];
        if (complete[node_index] && node->adopt_sorted_tracks(picked[node_index], node->get_tracks_version()))
            ++adopted;
    }
    return adopted;
}

} // namespace alp

void g_node_remove_tracks_recur(const node_ptr& ptr, const metadb_handle_list_t<pfc::alloc_fast_aggressive>& p_tracks)
{
    if (!ptr)
        return;

    size_t count{ptr->get_tracks().get_count()};

    if (!count)
        return;

    size_t index{};
    const metadb_handle_ptr* p_entries = ptr->get_tracks().get_ptr();
    const node_ptr* p_nodes = ptr->get_children().data();

    // Nocturne（2026-11-30）：節點的曲目包含底下所有子節點的曲目（process_level_recur_t 的 set_data 放整段），
    // 這個節點沒有要拔的曲目，子節點也不會有，不用往下走；遮罩也等找到才配置。
    // 原本每個節點都配置遮罩、走遍整棵樹：Columns UI 拖進度條時每約 30 ms 對播放中的曲目送一次 dispatch_refresh，
    // 每次在主執行緒花 7～22 ms（大多是配置遮罩的 malloc），進度條圓點停一格再跳一大步
    size_t first{count};
    for (size_t i{0}; i < count; i++) {
        if (pfc::bsearch_simple_inline_t(p_tracks.get_ptr(), p_tracks.get_count(), p_entries[i], index)) {
            first = i;
            break;
        }
    }
    if (first == count)
        return;

    bit_array_bittable mask(count);
    for (size_t i{first}; i < count; i++) {
        if (pfc::bsearch_simple_inline_t(p_tracks.get_ptr(), p_tracks.get_count(), p_entries[i], index))
            mask.set(i, true);
    }
    ptr->remove_tracks(mask);

    count = ptr->get_children().size();
    for (size_t i{0}; i < count; i++) {
        g_node_remove_tracks_recur(p_nodes[i], p_tracks);
    }
}

void AlbumListWindow::remove_nodes(metadb_handle_list_t<pfc::alloc_fast_aggressive>& p_tracks)
{
    g_node_remove_tracks_recur(m_root, p_tracks);
}

void AlbumListWindow::on_items_added(const pfc::list_base_const_t<metadb_handle_ptr>& p_const_data)
{
    if (m_library_v4.is_valid() && !m_library_v4->is_initialized())
        return;

    metadb_handle_list_t<pfc::alloc_fast_aggressive> to_add = p_const_data;
    metadb_handle_list_t<pfc::alloc_fast_aggressive> to_remove;

    update_tree(to_add, to_remove, true);
}

void AlbumListWindow::on_items_removed(const pfc::list_base_const_t<metadb_handle_ptr>& p_data_const)
{
    if (m_library_v4.is_valid() && !m_library_v4->is_initialized())
        return;

    metadb_handle_list_t<pfc::alloc_fast_aggressive> to_add;
    metadb_handle_list_t<pfc::alloc_fast_aggressive> to_remove = p_data_const;

    update_tree(to_add, to_remove, true);
}

void AlbumListWindow::on_items_modified(const pfc::list_base_const_t<metadb_handle_ptr>& p_const_data)
{
    // Nocturne（2026-12-13）：依資料夾檢視時，樹的形狀、節點名稱和送進清單的順序（%path_sort%）只看檔案路徑，
    // 改標籤、記播放次數、Columns UI 的 dispatch_refresh 都不會改到。原本照樣先拔掉再加回，沿路每一層資料夾都被標成要重排，
    // 還要再跑一次樹的插入（219 實測：播一首滿一分鐘記過播放次數後，下次點 01. 日文歌主執行緒多約 60 ms）。
    // 搜尋框有字（標籤變了可能改變符不符合）、勾了「用 fb2k 的排序」（排序可能看標籤）時照舊
    const bool has_filter_text = m_wnd_edit && GetWindowTextLength(m_wnd_edit) > 0;
    if (is_bydir() && !cfg_add_items_use_core_sort && !has_filter_text)
        return;

    metadb_handle_list_t<pfc::alloc_fast_aggressive> modified = p_const_data;

    update_tree(modified, modified, true);
}

void AlbumListWindow::on_items_modified_v2(metadb_handle_list_cref items, metadb_io_callback_v2_data& data)
{
    if (!m_library_v4->is_initialized())
        return;

    on_items_modified(items);
}

void AlbumListWindow::on_library_initialized()
{
    // Nocturne（2026-11-22）：開機第一次建樹改在背景算。主環境量過，原本在主執行緒同步建約 0.7 秒，
    // 這段期間標頭網頁向 fb2k 查資料都在排隊，主視窗淡入跟著延後
    if (cfg_populate_on_init)
        refresh_tree_in_background();
}

namespace {

// 開機背景建樹：樹建好時全曲庫排序還沒做完，最多再等這麼久（2026-12-16）。等不到就先把樹交出去讓主視窗淡入，
// 排完再換上（見 on_late_presort_done）。主環境平常排序比樹慢約 0.1 秒，關很久後第一次開慢 0.5 秒。
// 用 0：不等。219 模擬排序慢 0.5 秒，晚到的那份在交樹後 0.53～0.57 秒換上，淡入（約 0.58 秒）結束前就換好
constexpr std::chrono::milliseconds build_presort_wait_limit{0};

} // namespace

void AlbumListWindow::refresh_tree_in_background()
{
    if (!m_wnd_tv)
        return;

    if (m_library_v4.is_valid() && !m_library_v4->is_initialized())
        return;

    pfc::string8 pattern;
    if (m_wnd_edit)
        uGetWindowText(m_wnd_edit, pattern);

    // 搜尋框有字（搜尋過濾能不能在背景跑沒有文件可查）或樹已經建過：照原本在主執行緒同步建
    if (!pattern.is_empty() || m_populated) {
        refresh_tree();
        return;
    }

    pfc::hires_timer timer;
    timer.start();

    // get_all_items 只能在主執行緒呼叫；搜尋框是空的，所以不用過濾，build_nodes 開頭這行照做
    auto tracks = std::make_shared<metadb_handle_list_t<pfc::alloc_fast_aggressive>>();
    tracks->prealloc(1024);
    library_manager::get()->get_all_items(*tracks);
    m_filter_ptr.release();

    const auto generation = ++m_tree_build_generation;
    m_background_build_active = true;
    m_background_pending_add.remove_all();
    m_background_pending_remove.remove_all();

    // Nocturne（2026-12-16）：大資料夾的排序跟建樹同時做（見背景工作裡的說明）。條件同 start_presort：
    // 依資料夾檢視、沒勾「用 fb2k 的排序」；全曲庫不到門檻就不可能有大資料夾。設定在主執行緒先讀好
    const bool bydir = is_bydir();
    const bool presort_while_building
        = bydir && !cfg_add_items_use_core_sort && tracks->get_count() >= alp::large_folder_min_tracks;
    const bool show_root_node = cfg_show_root_node != 0;
    const auto main_thread_seconds = timer.query();

    // splitTask 會向 fb2k 登記這個工作：fb2k 關閉時會等它做完才結束，不會在建到一半時把媒體庫拆掉
    fb2k::splitTask([self = service_ptr_t<AlbumListWindow>{this}, tracks, bydir,
                        hierarchy = pfc::string8{get_hierarchy()}, generation, main_thread_seconds,
                        presort_while_building, show_root_node] {
        pfc::hires_timer build_timer;
        build_timer.start();

        // 開機後太早點大資料夾，要在主執行緒當場排（主環境卡 55～76 ms）；樹交出去之後才排，淡入要等樹，又不能接在建樹後面。
        // 全曲庫排序只要曲目清單、不用樹，所以另開一條執行緒跟建樹同時排：建樹大半是單執行緒（219 量過，路徑排序
        // 和遞迴建節點約 0.55 秒），排序用的是閒著的核心。建完樹再照排好的全曲庫挑出各大資料夾的歌（約幾 ms）。
        // 兩邊都只讀 tracks；排序動的是自己的複本。排序那條執行緒寫的變數，這邊要等 sort_done 成立或 join 之後才讀
        AlbumListWindow::BuildPresortStats presort;
        metadb_handle_list sorted_library;
        bool library_sorted{};
        double sort_seconds{};
        std::mutex sort_mutex;
        std::condition_variable sort_cv;
        bool sort_done{};
        std::thread sort_thread;
        if (presort_while_building) {
            presort.attempted = true;
            sort_thread = std::thread(
                [&tracks, &sorted_library, &library_sorted, &sort_seconds, &sort_mutex, &sort_cv, &sort_done] {
                    try {
                        pfc::hires_timer sort_timer;
                        sort_timer.start();
                        sorted_library.prealloc(tracks->get_count());
                        sorted_library.add_items(*tracks);
                        Node::s_sort_tracks_by_path(sorted_library);
                        sort_seconds = sort_timer.query();
                        library_sorted = true;
                    } catch (...) {
                        // 排序失敗不影響建樹，大資料夾留給計時排序
                    }
                    {
                        std::lock_guard lock(sort_mutex);
                        sort_done = true;
                    }
                    sort_cv.notify_one();
                });
        }

        node_ptr root;
        std::optional<std::string> error;
        try {
            alp::build_tree_nodes(root, self.get_ptr(), *tracks, bydir, hierarchy, false);
        } catch (std::exception const& e) {
            error = e.what();
            root.reset();
        }

        // 樹建好時排序還沒做完：最多等 build_presort_wait_limit。樹建失敗就不用挑了，直接等它結束
        bool sorted_in_time{true};
        if (sort_thread.joinable()) {
            pfc::hires_timer wait_timer;
            wait_timer.start();
            if (root && !error) {
                std::unique_lock lock(sort_mutex);
                sorted_in_time = sort_cv.wait_for(lock, build_presort_wait_limit, [&sort_done] { return sort_done; });
            }
            presort.wait_seconds = wait_timer.query();
        }

        // 沒等到：交樹之前先記下要換的大資料夾（節點、曲目清單複本、版本號，同計時排序的 PresortJob）。
        // 樹交出去之後主執行緒會改節點（補做建樹期間排隊的增減、使用者點了當場排），背景就不能再讀節點
        std::shared_ptr<std::vector<AlbumListWindow::PresortJob>> late_jobs;
        if (!sorted_in_time) {
            presort.late = true;
            late_jobs = std::make_shared<std::vector<AlbumListWindow::PresortJob>>();
            try {
                for (const auto& node : alp::collect_large_folders(root, show_root_node))
                    late_jobs->push_back(AlbumListWindow::PresortJob{node, node->get_tracks(), node->get_tracks_version()});
            } catch (...) {
                late_jobs->clear();
                presort.failed = true;
            }
        } else if (sort_thread.joinable()) {
            sort_thread.join();
            presort.sort_seconds = sort_seconds;

            if (!library_sorted) {
                presort.failed = true;
            } else if (root && !error) {
                pfc::hires_timer pick_timer;
                pick_timer.start();
                try {
                    presort.folders = alp::adopt_large_folders_from_sorted_library(root, sorted_library, show_root_node);
                } catch (...) {
                    presort.failed = true;
                }
                presort.pick_seconds = pick_timer.query();
            }
        }

        const auto build_seconds = main_thread_seconds + build_timer.query();

        fb2k::inMainThread([self, root = std::move(root), error = std::move(error), generation, build_seconds, presort] {
            self->on_background_tree_built(root, error, generation, build_seconds, presort);
        });

        if (!late_jobs)
            return;

        // 樹已經交出去（淡入開始）。同一個背景工作接著等排序做完，照名次挑出各大資料夾的歌，再送回主執行緒換上。
        // 還在同一個 splitTask 裡：fb2k 關閉時會等它做完，排序用到的區域變數也還在
        pfc::hires_timer handed_over_timer;
        handed_over_timer.start();
        sort_thread.join();
        presort.sort_seconds = sort_seconds;

        if (!library_sorted) {
            presort.failed = true;
        } else if (!presort.failed) {
            pfc::hires_timer pick_timer;
            pick_timer.start();
            try {
                std::vector<const metadb_handle_list*> lists;
                lists.reserve(late_jobs->size());
                for (const auto& job : *late_jobs)
                    lists.push_back(&job.tracks);

                std::vector<metadb_handle_list> picked;
                std::vector<uint8_t> complete;
                alp::pick_from_sorted_library(sorted_library, lists, picked, complete);

                for (size_t index{0}; index < late_jobs->size(); ++index) {
                    auto& job = (*late_jobs)[index];
                    if (!complete[index])
                        continue;
                    job.tracks = std::move(picked[index]);
                    job.sorted = true;
                    ++presort.folders;
                }
            } catch (...) {
                for (auto& job : *late_jobs)
                    job.sorted = false;
                presort.folders = 0;
                presort.failed = true;
            }
            presort.pick_seconds = pick_timer.query();
        }

        fb2k::inMainThread([self, late_jobs, generation, presort, handed_over_timer] {
            self->on_late_presort_done(*late_jobs, generation, presort, handed_over_timer.query());
        });
    });
}

void AlbumListWindow::on_background_tree_built(node_ptr root, std::optional<std::string> error, uint64_t generation,
    double build_seconds, BuildPresortStats presort)
{
    m_background_build_active = false;
    auto pending_add = std::move(m_background_pending_add);
    auto pending_remove = std::move(m_background_pending_remove);
    m_background_pending_add.remove_all();
    m_background_pending_remove.remove_all();

    // 背景在算的時候已經同步重建過（換檢視、搜尋框打字…），或視窗已經銷毀：這份結果作廢
    if (generation != m_tree_build_generation || !m_wnd_tv) {
        announce_tree_ready();
        return;
    }

    if (error) {
        pfc::string_formatter formatter;
        popup_message::g_show(formatter << "Album list panel: An error occurred while generating the tree ("
                                        << error->c_str() << ").",
            "Error", popup_message::icon_error);
        delete_all_nodes();
        announce_tree_ready();
        return;
    }

    pfc::hires_timer timer;
    timer.start();

    // 沒等到全曲庫排序就交樹：那份排完會送回來（on_late_presort_done）。在那之前計時排序先不排，
    // 免得跟它重複排同一批資料夾；要在 setup_tree_items 排計時之前設好
    if (presort.late) {
        m_boot_presort_pending = true;
        m_boot_presort_generation = generation;
    }

    {
        SetWindowRedraw(m_wnd_tv, FALSE);
        auto redraw_on_reset = gsl::finally([wnd_tv = m_wnd_tv] { SetWindowRedraw(wnd_tv, TRUE); });

        if (m_populated)
            delete_all_nodes();

        m_root = std::move(root);
        setup_tree_items();
    }

    restore_scroll_position();

    console::print("Album list panel: initialised in ", pfc::format_float(build_seconds + timer.query(), 0, 3),
        " s (built in background in ", pfc::format_float(build_seconds, 0, 3), " s, added to tree in ",
        pfc::format_float(timer.query(), 0, 3), " s)");
    // 沒等到的那份排完才印（見 on_late_presort_done）
    if (!presort.late) {
        if (presort.failed)
            console::print(
                "Album list panel: pre-sorting large folders while building the tree failed; left to the timer");
        else if (presort.attempted)
            console::print("Album list panel: pre-sorted ", presort.folders,
                " large folders while building the tree (library sorted alongside in ",
                pfc::format_float(presort.sort_seconds, 0, 3), " s, waited ",
                pfc::format_float(presort.wait_seconds, 0, 3), " s after the tree, picked in ",
                pfc::format_float(presort.pick_seconds, 0, 3), " s)");
    }
    announce_tree_ready();

    // 背景在算的期間媒體庫有增刪改（那時 update_tree 會直接跳過），補做那些曲目。
    // 排到下一輪再做：Columns UI 收到上面「建好了」之後淡入主視窗的那一步也排在主執行緒佇列裡，讓它先走
    if (pending_add.get_count() || pending_remove.get_count()) {
        fb2k::inMainThread([self = service_ptr_t<AlbumListWindow>{this}, generation,
                               pending_add = std::move(pending_add), pending_remove = std::move(pending_remove)]() mutable {
            if (generation != self->m_tree_build_generation || !self->m_wnd_tv || !self->m_populated)
                return;

            pfc::hires_timer timer;
            timer.start();

            // 同一首可能被通知好幾次（改標籤＝先拔再加）：要加的去掉重複，只加現在還在媒體庫裡的
            // （途中先加又被刪掉的不要加回去）；要拔的重複沒關係，update_tree 會排序後二分搜尋
            pending_add.sort_by_pointer_remove_duplicates();
            const auto library = library_manager::get();
            bit_array_bittable not_in_library(pending_add.get_count());
            for (size_t index{0}; index < pending_add.get_count(); ++index)
                not_in_library.set(index, !library->is_item_in_library(pending_add[index]));
            pending_add.remove_mask(not_in_library);

            const auto added = pending_add.get_count();
            const auto removed = pending_remove.get_count();
            self->update_tree(pending_add, pending_remove, true);
            console::print("Album list panel: applied ", added, " added / ", removed,
                " removed tracks queued during background build in ", pfc::format_float(timer.query(), 0, 3), " s");
        });
    }
}

void AlbumListWindow::setup_tree_items()
{
    if (!m_root || !m_root->get_tracks().get_count()) {
        delete_all_nodes();
    } else if (m_root) {
        auto new_selection = TreeViewPopulator::s_setup_tree(m_wnd_tv, TVI_ROOT, m_root, m_node_state, 0, 0);
        ranges::insert(m_selection, new_selection);
        m_cleaned_selection.reset();
    }

    if (m_node_state && (!m_library_v4.is_valid() || m_library_v4->is_initialized()))
        m_node_state.reset();

    m_populated = true;

    m_node_state.reset();

    schedule_presort();
}

namespace {

// 排序時間大致跟首數成正比（5 萬首約 80 ms），這個數以下當場排不到 10 ms，不用先排。
// 大資料夾專用清單用同一個門檻（見 playlist_utils.h）
constexpr size_t presort_min_tracks = alp::large_folder_min_tracks;
// 樹有變動後等這麼久才排：避開連續匯入，期間又有變動就重新倒數
constexpr UINT presort_delay_ms = 3000;
// 視窗建好後第一次只等這麼久（2026-12-16）：開機那次沒有連續匯入要避，只要等 Columns UI 淡入主視窗結束（約 0.6 秒）。
// 開機後太早點大資料夾，還沒排好就要在主執行緒當場排（主環境卡 55～76 ms），所以盡量早點排
constexpr UINT presort_first_delay_ms = 800;

} // namespace

void AlbumListWindow::schedule_presort()
{
    // 開機排序還在跑（沒等到全曲庫排序就交樹）時一樣：記下來，那份換完再排
    if (m_presort_running || m_boot_presort_pending) {
        m_presort_again = true;
        return;
    }

    if (!get_wnd())
        return;

    // 第一次用短的等待；短的還沒到樹又變了（例如背景建樹期間排隊的增減），改回一般的等待重新倒數
    const bool first = m_presort_first_pending;
    m_presort_first_pending = false;
    m_presort_timer_short = first;
    SetTimer(get_wnd(), PRESORT_TIMER_ID, first ? presort_first_delay_ms : presort_delay_ms, nullptr);
}

void AlbumListWindow::on_presort_timer()
{
    if (m_presort_timer_short) {
        // 開機那次提早的計時只排序。清專用清單會在主執行緒刪清單，不跟著提早到淡入剛結束的時候：
        // 再排一次一般的計時（正在排的話排完才排），在那一次清
        m_presort_timer_short = false;
        start_presort();
        schedule_presort();
        return;
    }

    start_presort();
    purge_stale_folder_playlists();
}

void AlbumListWindow::start_presort()
{
    if (!m_root || !m_populated || !m_wnd_tv)
        return;

    // 只處理依資料夾檢視、沒勾「用 fb2k 的排序」（共用排序只有這種排法）；搜尋框有字時樹是過濾過的，不排
    if (!is_bydir() || cfg_add_items_use_core_sort)
        return;

    if (m_wnd_edit && GetWindowTextLength(m_wnd_edit) > 0)
        return;

    if (m_presort_running || m_boot_presort_pending) {
        m_presort_again = true;
        return;
    }

    const auto jobs = std::make_shared<std::vector<PresortJob>>();

    // 子節點的首數不會比上層多，上層不到門檻就不用往下找
    std::function<void(const node_ptr&)> collect = [&](const node_ptr& node) {
        if (node->get_num_tracks() < presort_min_tracks)
            return;

        // 根節點沒顯示時點不到，不用排
        const bool shown = node->m_level > 0 || cfg_show_root_node;
        if (shown && !node->is_tracks_sorted())
            jobs->push_back(PresortJob{node, node->get_tracks(), node->get_tracks_version()});

        for (const auto& child : node->get_children())
            collect(child);
    };
    collect(m_root);

    if (jobs->empty())
        return;

    m_presort_running = true;

    // splitTask 會向 fb2k 登記這個工作：fb2k 關閉時會等它做完才結束
    fb2k::splitTask([self = service_ptr_t<AlbumListWindow>{this}, jobs] {
        pfc::hires_timer timer;
        timer.start();

        for (auto& job : *jobs) {
            try {
                Node::s_sort_tracks_by_path(job.tracks);
                job.sorted = true;
            } catch (std::exception const&) {
                job.sorted = false;
            }
        }

        const auto seconds = timer.query();
        fb2k::inMainThread([self, jobs, seconds] { self->on_presort_done(*jobs, seconds); });
    });
}

void AlbumListWindow::on_presort_done(std::vector<PresortJob>& jobs, double seconds)
{
    m_presort_running = false;

    size_t applied{};
    for (auto& job : jobs) {
        if (!job.sorted)
            continue;

        // 節點已經不在（樹重建過）、使用者搶先點了、曲目變過：這份丟掉
        if (const auto node = job.node.lock(); node && node->adopt_sorted_tracks(job.tracks, job.version))
            ++applied;
    }

    console::print("Album list panel: pre-sorted ", jobs.size(), " large folders in background in ",
        pfc::format_float(seconds, 0, 3), " s (applied ", applied, ")");

    if (m_presort_again) {
        m_presort_again = false;
        schedule_presort();
    }
}

void AlbumListWindow::on_late_presort_done(
    std::vector<PresortJob>& jobs, uint64_t generation, BuildPresortStats stats, double seconds_after_tree)
{
    // 交樹時那份結果已經作廢（期間重建過，見 on_background_tree_built），沒登記過，計時排序也沒被擋
    if (!m_boot_presort_pending || generation != m_boot_presort_generation)
        return;

    m_boot_presort_pending = false;

    // 期間整棵樹重建過（換檢視、搜尋框打字…）或視窗已經銷毀：整批丟掉。
    // 節點已經不在、使用者搶先點了（主執行緒當場排好）、曲目變過（補做排隊的增減）：那一份丟掉
    size_t applied{};
    if (generation == m_tree_build_generation && m_wnd_tv) {
        for (auto& job : jobs) {
            if (!job.sorted)
                continue;

            if (const auto node = job.node.lock(); node && node->adopt_sorted_tracks(job.tracks, job.version))
                ++applied;
        }
    }

    if (stats.failed)
        console::print("Album list panel: pre-sorting large folders after the tree was handed over failed (waited ",
            pfc::format_float(stats.wait_seconds, 0, 3), " s for the library sort); left to the timer");
    else
        console::print("Album list panel: pre-sorted ", stats.folders, " of ", jobs.size(),
            " large folders after the tree was handed over (library sorted alongside in ",
            pfc::format_float(stats.sort_seconds, 0, 3), " s, waited ", pfc::format_float(stats.wait_seconds, 0, 3),
            " s, applied ", applied, " / discarded ", stats.folders - applied, " ",
            pfc::format_float(seconds_after_tree, 0, 3), " s after handing over the tree, picked in ",
            pfc::format_float(stats.pick_seconds, 0, 3), " s)");

    // 交樹時排的計時被擋下來了（見 schedule_presort），換完再排一次：沒換上的資料夾、期間的增減照計時排
    m_presort_again = false;
    schedule_presort();
}

void AlbumListWindow::purge_stale_folder_playlists()
{
    if (!m_root || !m_populated || !m_wnd_tv)
        return;

    // 專用清單只在依資料夾檢視、沒勾「用 fb2k 的排序」時用；切到別種檢視時先留著（可能只是暫時切過去）。
    // 搜尋框有字時樹是過濾過的，節點找不到不代表資料夾不在，不清
    if (!is_bydir() || cfg_add_items_use_core_sort || filter_has_text())
        return;

    alp::purge_folder_playlists(m_view, [this](const std::string& path) {
        bool exact{};
        const auto node = find_node_by_path(path, exact);
        return exact && node && node->get_num_tracks() >= alp::large_folder_min_tracks;
    });
}

void AlbumListWindow::announce_tree_ready()
{
    // 只在開機時宣告過「待建」才回報，而且只回報一次（自編版 Columns UI 開機時等它才淡入主視窗）
    if (!m_tree_pending_announced || m_tree_ready_announced)
        return;

    m_tree_ready_announced = true;
    console::print(alp::tree_ready_marker);
}

void AlbumListWindow::update_tree(metadb_handle_list_t<pfc::alloc_fast_aggressive>& to_add,
    metadb_handle_list_t<pfc::alloc_fast_aggressive>& to_remove, bool preserve_existing)
{
    if (preserve_existing && !m_populated) {
        // Nocturne：背景建樹還沒套用前收到的增刪改，記下來，套用完再補（見 on_background_tree_built）
        if (m_background_build_active) {
            m_background_pending_add.add_items(to_add);
            m_background_pending_remove.add_items(to_remove);
        }
        return;
    }

    SetWindowRedraw(m_wnd_tv, FALSE);
    std::optional redraw_on_reset = gsl::finally([wnd_tv = m_wnd_tv] { SetWindowRedraw(wnd_tv, TRUE); });

    if (!preserve_existing && m_populated)
        delete_all_nodes();

    if (preserve_existing && to_remove.get_count()) {
        mmh::in_place_sort(to_remove, pfc::compare_t<metadb_handle_ptr, metadb_handle_ptr>, false);
    }

    try {
        if (preserve_existing)
            remove_nodes(to_remove);
        build_nodes(to_add, preserve_existing);
    } catch (pfc::exception const& e) {
        pfc::string_formatter formatter;
        popup_message::g_show(
            formatter << "Album list panel: An error occurred while generating the tree (" << e << ").", "Error",
            popup_message::icon_error);
        delete_all_nodes();
        announce_tree_ready();
        return;
    }

    setup_tree_items();
    resort_tree_children();

    redraw_on_reset.reset();

    restore_scroll_position();

    announce_tree_ready();
}

void AlbumListWindow::resort_tree_children()
{
    auto nodes = std::move(m_tree_children_to_resort);
    m_tree_children_to_resort.clear();

    for (auto& weak_node : nodes) {
        const auto node = weak_node.lock();
        if (!node || !node->m_children_inserted)
            continue;

        // 根節點不顯示時，它的子項目在樹的最上層
        const HTREEITEM parent = node->m_ti ? node->m_ti : (node->m_level == 0 ? TVI_ROOT : nullptr);
        if (!parent)
            continue;

        // 顯示序號是子節點在節點順序裡的位置，setup_tree_items 剛照現在的順序更新過
        TVSORTCB sort{};
        sort.hParent = parent;
        sort.lParam = 0;
        sort.lpfnCompare = [](LPARAM left, LPARAM right, LPARAM) -> int {
            const auto left_index = reinterpret_cast<Node*>(left)->get_display_index().value_or(0);
            const auto right_index = reinterpret_cast<Node*>(right)->get_display_index().value_or(0);
            return left_index < right_index ? -1 : (left_index > right_index ? 1 : 0);
        };
        TreeView_SortChildrenCB(m_wnd_tv, &sort, FALSE);
    }
}

void AlbumListWindow::refresh_tree(bool preserve_state)
{
    TRACK_CALL_TEXT("album_list_panel_refresh_tree");

    if (!m_wnd_tv)
        return;

    if (m_library_v4.is_valid() && !m_library_v4->is_initialized())
        return;

    pfc::hires_timer timer;
    timer.start();

    // Nocturne：同步重建了，之前丟到背景、還沒回來的建樹結果作廢
    ++m_tree_build_generation;

    if (preserve_state && m_root)
        m_node_state = m_root->get_state(m_selection);

    metadb_handle_list_t<pfc::alloc_fast_aggressive> to_add;
    metadb_handle_list_t<pfc::alloc_fast_aggressive> to_remove;
    to_add.prealloc(1024);
    library_manager::get()->get_all_items(to_add);

    update_tree(to_add, to_remove, false);

    console::print("Album list panel: initialised in ", pfc::format_float(timer.query(), 0, 3), " s");
}
