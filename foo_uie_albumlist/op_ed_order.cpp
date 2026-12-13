#include "stdafx.h"

#include <numeric>

#include "op_ed_order.h"

namespace alp {

namespace {

// 曲庫裡 OP 檔名前面常有零寬空格（U+200B），用來讓 OP 照檔名排在 ED 前面
constexpr std::string_view zero_width_space = "\xe2\x80\x8b";

void skip_spaces(std::string_view& text)
{
    while (!text.empty() && text.front() == ' ')
        text.remove_prefix(1);
}

// 到最後一個斜線為止（含斜線）是資料夾，後面是檔名
std::string_view directory_of(std::string_view path)
{
    const auto pos = path.find_last_of("\\/");
    return pos == std::string_view::npos ? std::string_view{} : path.substr(0, pos + 1);
}

std::string_view file_name_of(std::string_view path)
{
    const auto pos = path.find_last_of("\\/");
    return pos == std::string_view::npos ? path : path.substr(pos + 1);
}

} // namespace

std::optional<OpEdKey> parse_op_ed_file_name(std::string_view name)
{
    while (name.starts_with(zero_width_space))
        name.remove_prefix(zero_width_space.size());

    // 只認大寫，免得把 op、ed 開頭的英文歌名當成 OP／ED
    OpEdKey key;
    if (name.starts_with("OP"))
        key.is_op = true;
    else if (name.starts_with("ED"))
        key.is_op = false;
    else
        return {};
    name.remove_prefix(2);
    skip_spaces(name);

    size_t digits = 0;
    while (digits < name.size() && name[digits] >= '0' && name[digits] <= '9') {
        if (digits == 4)
            return {};
        key.number = key.number * 10 + static_cast<unsigned>(name[digits] - '0');
        ++digits;
    }
    // 沒有編號的「OP - 歌名」「ED - 歌名」是整部只有一首，位置不動
    if (digits == 0)
        return {};
    name.remove_prefix(digits);
    skip_spaces(name);

    // 後面要接「-」或副檔名的「.」，「OPEN…」「OP & ED」這種都不算
    if (name.empty() || (name.front() != '-' && name.front() != '.'))
        return {};

    return key;
}

void interleave_numbered_op_ed(metadb_handle_list& tracks)
{
    const size_t count = tracks.get_count();
    if (count < 2)
        return;

    std::vector<size_t> order(count);
    std::iota(order.begin(), order.end(), size_t{0});
    bool changed = false;

    std::vector<size_t> slots;
    std::vector<std::pair<OpEdKey, size_t>> numbered;

    size_t run_start = 0;
    while (run_start < count) {
        const std::string_view directory = directory_of(tracks[run_start]->get_path());
        size_t run_end = run_start + 1;
        while (run_end < count && directory_of(tracks[run_end]->get_path()) == directory)
            ++run_end;

        slots.clear();
        numbered.clear();
        for (size_t index = run_start; index < run_end; ++index) {
            if (const auto key = parse_op_ed_file_name(file_name_of(tracks[index]->get_path()))) {
                slots.emplace_back(index);
                numbered.emplace_back(*key, index);
            }
        }

        if (numbered.size() >= 2) {
            // 編號小的在前，同號 OP 在前，再一樣就照原本的先後
            std::ranges::stable_sort(numbered, [](const auto& left, const auto& right) {
                if (left.first.number != right.first.number)
                    return left.first.number < right.first.number;
                return left.first.is_op && !right.first.is_op;
            });
            for (size_t n = 0; n < slots.size(); ++n) {
                if (order[slots[n]] != numbered[n].second)
                    changed = true;
                order[slots[n]] = numbered[n].second;
            }
        }

        run_start = run_end;
    }

    if (changed)
        tracks.reorder(order.data());
}

bool interleave_numbered_op_ed(std::vector<node_ptr>& children)
{
    std::vector<size_t> slots;
    std::vector<std::pair<OpEdKey, node_ptr>> numbered;

    for (size_t index = 0; index < children.size(); ++index) {
        const auto& child = children[index];
        if (child->get_num_children() != 0)
            continue;
        if (const auto key = parse_op_ed_file_name(child->get_name())) {
            slots.emplace_back(index);
            numbered.emplace_back(*key, child);
        }
    }

    if (numbered.size() < 2)
        return false;

    std::ranges::stable_sort(numbered, [](const auto& left, const auto& right) {
        if (left.first.number != right.first.number)
            return left.first.number < right.first.number;
        return left.first.is_op && !right.first.is_op;
    });

    bool changed = false;
    for (size_t n = 0; n < slots.size(); ++n) {
        if (children[slots[n]] != numbered[n].second)
            changed = true;
        children[slots[n]] = numbered[n].second;
    }
    return changed;
}

} // namespace alp
