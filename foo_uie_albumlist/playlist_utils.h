#pragma once

namespace alp {

// 自編版新增（2026-11-11）：暫時隱藏伴奏版。開關是 fb2k 共用設定（Columns UI 的 Nocturne 設定頁「介面」分頁寫入），
// 開著時送進自動送出播放清單（「目前選取資料夾」）的歌會略過檔名或歌名含 Instrumental、Off Vocal、カラオケ 等字的版本；
// 只影響自動送出的清單，右鍵「送到播放清單」等其他送法不變
inline constexpr char hide_instrumental_config_key[] = "nocturne.folderTree.hideInstrumental";
// 預設開（2026-11-12 使用者決定，朋友版也一樣）：沒存過這個設定的環境一律隱藏；已手動切過的照存的值
inline constexpr bool hide_instrumental_default = true;
// 關鍵字（設定頁可改，用分號分隔、不分大小寫，比對檔名與歌名）；預設值要跟 Columns UI 的 tab_next_track_toast.cpp 一致。
// 「inst」只放有括號或句點的寫法，免得把 Instinct 之類的歌名也藏掉
inline constexpr char hide_instrumental_keywords_config_key[] = "nocturne.folderTree.hideInstrumental.keywords";
inline constexpr char hide_instrumental_keywords_default[]
    = "instrumental;inst.;(inst;[inst;inst);inst];inst ver;-inst-;game inst;off vocal;off-vocal;offvocal;karaoke;\xE3\x82\xAB\xE3\x83\xA9\xE3\x82"
      "\xAA\xE3\x82\xB1;backing track;without vocal;\xE4\xBC\xB4\xE5\xA5\x8F"; // …;カラオケ;…;伴奏
// 「自訂關鍵字」開關：關著（預設）一律用上面的預設值，開著才用設定頁輸入的關鍵字
inline constexpr char hide_instrumental_custom_config_key[] = "nocturne.folderTree.hideInstrumental.customKeywords";
inline constexpr bool hide_instrumental_custom_default = false;
bool is_hide_instrumental_enabled();

// 自編版新增（2026-12-14）：大資料夾專用清單。點 5 萬首的資料夾時把主清單（「目前選取資料夾」）清空再加入，
// fb2k 主執行緒要卡約 0.15 秒（大半是其他元件在處理加歌事件），所以這個首數以上的資料夾各有一份自己的清單，
// 內容固定是那個資料夾的歌，點了只切換過去。
// - 清單名稱是「主清單名稱｜節點路徑」，清單上另外寫一個屬性當標記（值是節點路徑，格式同 %albumlist_sent_path%）
// - 自編版 Columns UI 的分頁列不替帶標記的清單建分頁，它作用中時亮主清單那一頁；
//   分頁列建立時會設環境變數 NOCTURNE_TABS_HIDE_FOLDER_LISTS，這邊看到才啟用（配舊版 Columns UI 時照舊全部送主清單）
// - 第一次點才建；每次點都跟樹上的內容比對，不一樣才改
// - 只在「這次選取的就是樹上那個資料夾全部的歌」時用：只選了一個節點、依資料夾檢視、搜尋框沒字、沒勾「用 fb2k 的排序」。
//   前兩項由視窗判斷後用 whole_folders 傳進來
// 下面說的「資料夾清單」＝主清單加上所有專用清單
// 門檻跟背景預排（AlbumListWindow::start_presort）同一個，算的是過濾伴奏版之前的首數
inline constexpr size_t large_folder_min_tracks = 5000;

void send_tracks_to_playlist(const metadb_handle_list& tracks, bool replace_contents);
// 作用中的是專用清單、又要換掉整份內容時，改送進資料夾清單（不然別的資料夾的歌會被換進某個大資料夾的專用清單）
void send_nodes_to_playlist(
    const std::vector<node_ptr>& nodes, bool replace_contents, bool create_new, const char* view, bool whole_folders);
// activate＝送完切到那個播放清單（設定改了重新整理時傳 false，不要把使用者正在看的分頁換掉）
void send_nodes_to_autosend_playlist(
    const std::vector<node_ptr>& nodes, const char* view, bool whole_folders, bool b_play, bool activate = true);
// 自編版新增（2026-11-18）：再單擊已選取的資料夾時重新送一次。不清空重建（清空會讓播放清單捲回最上面、
// 正在播的那首脫離清單），只把差異套上去：移除多的、補上少的、順序不同才重排；焦點放回原本那首。
// 完全沒變時把最後一首拿掉再放回原位，讓標頭收到清單變動事件、重新整理
void refresh_autosend_playlist(const std::vector<node_ptr>& nodes, const char* view, bool whole_folders);
// 正在看的播放清單是不是資料夾清單（主清單還沒建立過也算不是）
bool is_autosend_playlist_active(const char* view);
// 這份清單是不是資料夾清單
bool is_folder_playlist(size_t playlist, const char* view);
// 這次選取的節點該顯示在哪一份資料夾清單；那一份還沒建立過回傳 pfc_infinite
size_t find_playlist_for_nodes(const std::vector<node_ptr>& nodes, const char* view, bool whole_folders);
// 拿掉沒人要的專用清單：keep 收到清單標記裡的節點路徑，回傳 false 的移除（正在看的、正在播的那份先留著，下次再看）。
// 沒啟用專用清單時（換回舊版 Columns UI，專用清單會變成一堆多出來的分頁）全部移除。
// 移除的清單會進 History（分頁列右鍵那個選單），順手把那幾筆清掉
void purge_folder_playlists(const char* view, const std::function<bool(const std::string&)>& keep);
// 自編版新增（2026-12-09）：正在播的這首開始播時，送歌的那份清單顯示的是哪個節點
// （從最上層一路下來的名稱用「\」接起來，格式同 %albumlist_sent_path%）。
// 歌不是從那份清單播的、沒在播、或 fb2k 重開後還沒換過歌時是空字串。只能在主執行緒呼叫
std::string get_playing_origin_path();

} // namespace alp
