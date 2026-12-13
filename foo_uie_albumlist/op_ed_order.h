#pragma once

namespace alp {

// 檔名開頭是「OP數字」「ED數字」的歌（Nocturne：動畫 OP、ED 照第幾首交錯排）
struct OpEdKey {
    bool is_op{};
    unsigned number{};
};

// 沒有編號或不是 OP／ED 時回傳空值，這些歌不參與交錯
std::optional<OpEdKey> parse_op_ed_file_name(std::string_view file_name);

// 照路徑排好之後再做一遍：同一個資料夾連在一起的那一段裡，有編號的 OP、ED 改成
// 「編號小的在前、同號 OP 在前」，只填回它們原本佔的位置，其他歌不動
void interleave_numbered_op_ed(metadb_handle_list& tracks);

// 資料夾樹裡同一個資料夾底下的單首（沒有子節點、名稱就是檔名）也照同樣的規則排，
// 跟送進清單的順序一致；子資料夾的位置不動。有換過順序時回傳 true
bool interleave_numbered_op_ed(std::vector<node_ptr>& children);

} // namespace alp
