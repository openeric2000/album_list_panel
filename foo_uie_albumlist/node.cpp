#include "stdafx.h"

#include "op_ed_order.h"

void Node::sort_children()
{
    const auto count = m_children.size();
    mmh::Permutation permutation(count);

    mmh::sort_get_permutation(
        m_children, permutation,
        [](auto& left, auto& right) { return StrCmpLogicalW(left->get_name_utf16(), right->get_name_utf16()); }, false,
        false, true);

    mmh::destructive_reorder(m_children, permutation);

    // 照資料夾結構瀏覽時，單首的 OP、ED 跟送進清單一樣照第幾首交錯排
    m_op_ed_reordered = m_bydir && alp::interleave_numbered_op_ed(m_children);

    concurrency::parallel_for(size_t{0}, count, [this](size_t n) { m_children[n]->sort_children(); });
}

std::vector<node_ptr> Node::get_parents() const
{
    std::vector<node_ptr> parents;
    node_ptr parent = get_parent();

    while (parent) {
        parents.emplace_back(parent);
        parent = parent->get_parent();
    }

    return parents;
}

std::vector<node_ptr> Node::get_hierarchy()
{
    auto nodes = get_parents() | ranges::actions::reverse;
    nodes.emplace_back(shared_from_this());
    return nodes;
}

void Node::sort_tracks()
{
    if (m_sorted)
        return;

    if (m_bydir && !cfg_add_items_use_core_sort) {
        s_sort_tracks_by_path(m_tracks);
        m_sorted = true;
        return;
    }

    service_ptr_t<titleformat_object> script;

    if (cfg_add_items_use_core_sort) {
        script = playlist_incoming_item_filter_v4::get()->get_incoming_item_sorter();
    } else {
        pfc::string8 tf_string;
        if (m_bydir)
            tf_string = "%path_sort%";
        else {
            tf_string = m_window->get_hierarchy();
            tf_string += "|%path_sort%";
        }
        titleformat_compiler::get()->compile(script, tf_string);
    }

    if (script.is_valid())
        fbh::sort_metadb_handle_list_by_format(m_tracks, script, nullptr);

    // 動畫 OP、ED 照第幾首交錯排（OP1、ED1、OP2、ED2）；選了 fb2k 核心排序時照核心的不插手
    if (!cfg_add_items_use_core_sort)
        alp::interleave_numbered_op_ed(m_tracks);

    m_sorted = true;
}

namespace {

// 一首歌的排序鍵：完整路徑轉成 UTF-16，路徑分隔符換成 \0，每一段各自是一個以 \0 結尾的字串
struct PathSortKey {
    std::wstring text;
    std::vector<uint32_t> starts; // 每一段在 text 裡從哪裡開始
    uint32_t subsong{};
};

// Nocturne（2026-12-16）：逐段比，跟樹（Node::sort_children 每一層比名稱）一樣。
// 原本拿 %path_sort% 整串一起比，「WHITE ALBUM」和「WHITE ALBUM 2」比到第 12 個字元時是分隔符對空白，
// 空白排在前面，清單變成二代在前、樹上卻是一代在前
int compare_path_sort_keys(const PathSortKey& left, const PathSortKey& right)
{
    const auto count = std::min(left.starts.size(), right.starts.size());

    for (size_t index{}; index < count; ++index) {
        const wchar_t* left_segment = left.text.data() + left.starts[index];
        const wchar_t* right_segment = right.text.data() + right.starts[index];

        // 同一個資料夾的歌前面幾段都一樣，先用快的比法跳過
        if (wcscmp(left_segment, right_segment) == 0)
            continue;

        if (const int result = StrCmpLogicalW(left_segment, right_segment))
            return result;
    }

    if (left.starts.size() != right.starts.size())
        return left.starts.size() < right.starts.size() ? -1 : 1;

    // 同一個檔（cue 的分軌）照第幾軌
    return pfc::compare_t(left.subsong, right.subsong);
}

} // namespace

void Node::s_sort_tracks_by_path(metadb_handle_list& tracks)
{
    const auto count = tracks.get_count();
    std::vector<PathSortKey> keys(count);

    concurrency::parallel_for(size_t{0}, count, [&tracks, &keys](size_t n) {
        auto& key = keys[n];
        key.text = pfc::stringcvt::string_wide_from_utf8(tracks[n]->get_path()).get_ptr();
        key.subsong = tracks[n]->get_subsong_index();
        key.starts.push_back(0);

        for (size_t position{}; position < key.text.size(); ++position) {
            const auto c = key.text[position];
            if (c == L'\\' || c == L'/' || c == L'|') {
                key.text[position] = L'\0';
                key.starts.push_back(gsl::narrow_cast<uint32_t>(position + 1));
            }
        }
    });

    mmh::Permutation permutation(count);
    mmh::sort_get_permutation(keys, permutation, compare_path_sort_keys, true, false, true);
    tracks.reorder(permutation.data());

    // 動畫 OP、ED 照第幾首交錯排（OP1、ED1、OP2、ED2）
    alp::interleave_numbered_op_ed(tracks);
}

bool Node::adopt_sorted_tracks(metadb_handle_list& sorted, uint32_t version)
{
    // 已經排過（使用者搶先點了，主執行緒當場排好）、或交出去之後曲目變過：不換
    if (m_sorted || version != m_tracks_version || sorted.get_count() != m_tracks.get_count())
        return false;

    m_tracks = std::move(sorted);
    m_sorted = true;
    return true;
}

Node::Node(std::string name, AlbumListWindow* window, uint16_t level, std::weak_ptr<Node> parent)
    : m_level(level)
    , m_parent(std::move(parent))
    , m_name(std::move(name))
    , m_window(window)
{
}

void Node::remove_tracks(pfc::bit_array& mask)
{
    m_tracks.remove_mask(mask);
    ++m_tracks_version;
}

void Node::set_data(const pfc::list_base_const_t<metadb_handle_ptr>& p_data, bool b_keep_existing)
{
    if (!b_keep_existing)
        m_tracks.remove_all();
    m_tracks.add_items(p_data);
    m_sorted = false;
    ++m_tracks_version;
}

alp::SavedNodeState Node::get_state(const std::unordered_set<node_ptr>& selection)
{
    alp::SavedNodeState state;
    state.name = m_name;
    state.expanded = m_expanded;
    state.selected = selection.contains(this->shared_from_this());

    state.children = m_children | std::ranges::views::filter([&selection](auto& child) {
        return child->is_expanded() || selection.contains(child);
    }) | std::ranges::views::transform([&selection](auto& child) { return child->get_state(selection); })
        | ranges::to_vector;

    return state;
}

std::tuple<std::vector<node_ptr>::const_iterator, std::vector<node_ptr>::const_iterator> Node::find_child(
    std::string_view name) const
{
    const auto value_utf16 = pfc::stringcvt::string_wide_from_utf8(name.data(), name.size());

    return std::ranges::equal_range(
        m_children, value_utf16.get_ptr(),
        [](const wchar_t* left, const wchar_t* right) { return StrCmpLogicalW(left, right) < 0; },
        [](auto& node) { return node->get_name_utf16(); });
}

node_ptr Node::find_or_add_child(std::string name, bool b_find, bool& b_new)
{
    if (!b_find)
        return add_child_v2(std::move(name));

    if (m_op_ed_reordered) {
        // 單首交錯排過，子節點不完全照名稱排，逐一比對名稱
        const auto value_utf16 = pfc::stringcvt::string_wide_from_utf8(name.data(), name.size());
        const auto existing = std::ranges::find_if(
            m_children, [&](auto& node) { return StrCmpLogicalW(node->get_name_utf16(), value_utf16.get_ptr()) == 0; });

        if (existing != m_children.end()) {
            b_new = false;
            return *existing;
        }

        // 要插入新節點：先恢復名稱順序，下面照原本的方式二分搜尋插進去。
        // 同一層後面可能還要插別的，先不交錯排；這一層處理完由 reorder_children_after_change 一次排好
        std::ranges::stable_sort(m_children,
            [](auto& left, auto& right) { return StrCmpLogicalW(left->get_name_utf16(), right->get_name_utf16()) < 0; });
        m_op_ed_reordered = false;
    }

    auto [start, end] = find_child(name);

    if (start != end) {
        b_new = false;
        return *start;
    }

    b_new = true;

    return *m_children.insert(start, std::make_shared<Node>(name, m_window, m_level + 1, this->shared_from_this()));
}

node_ptr Node::add_child_v2(std::string name)
{
    node_ptr temp = std::make_shared<Node>(std::move(name), m_window, m_level + 1, this->shared_from_this());
    m_children.emplace_back(temp);
    return temp;
}

void Node::reorder_children_after_change()
{
    // 依格式檢視不交錯排；插入時已照名稱二分搜尋插好，刪除不改其他節點的先後，樹上的位置本來就對
    if (!m_bydir)
        return;

    std::ranges::stable_sort(m_children,
        [](auto& left, auto& right) { return StrCmpLogicalW(left->get_name_utf16(), right->get_name_utf16()) < 0; });
    m_op_ed_reordered = alp::interleave_numbered_op_ed(m_children);

    // 樹上已有的項目不會自己移動（新項目只會插在前一個兄弟後面），順序可能跟節點對不上：
    // 交給視窗在插完新項目後重排。沒變的話重排也只是原地不動
    if (m_children_inserted && m_window)
        m_window->m_tree_children_to_resort.emplace_back(weak_from_this());
}

void Node::mark_tracks_unsorted()
{
    apply_function([](auto& node) {
        node.m_sorted = false;
        ++node.m_tracks_version;
    });
}

void Node::purge_empty_children(HWND wnd)
{
    bool removed{};

    for (auto iter = m_children.begin(); iter != m_children.end();) {
        auto& child = *iter;

        if (child->get_tracks().get_count()) {
            ++iter;
            continue;
        }

        if (m_window && m_window->m_selection.contains(child)) {
            m_window->m_selection.erase(child);
            m_window->m_cleaned_selection.reset();
        }

        if (child->m_ti)
            TreeView_DeleteItem(wnd, child->m_ti);

        iter = m_children.erase(iter);
        removed = true;
    }

    // Nocturne（2026-12-13）：交錯排看的是名稱順序裡 OP／ED 佔的位置，少了一首，其他歌的位置可能跟重開後不同
    if (removed)
        reorder_children_after_change();
}
