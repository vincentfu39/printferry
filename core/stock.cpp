// 線材、列印佇列、保養與花費。都只是這塊板子上的紀錄，不影響印表機正在做的事。
#include "app.h"
#include "cj.h"
#include <algorithm>
#include <cmath>

namespace xlb {

static constexpr size_t MAX_SPOOLS = 20, MAX_QUEUE = 20;

// 去掉控制字元，並且不切斷中文字
static std::string clip(const std::string &s, size_t max) {
  std::string o; for (unsigned char c : s) if (c >= 0x20 && c != 0x7F) o += (char)c;
  o = trim(o);
  if (o.size() > max) { while (max && ((unsigned char)o[max] & 0xC0) == 0x80) max--; o.resize(max); }
  return trim(o);
}
static bool color_ok(const std::string &c) { return c.empty() || (c.size() == 7 && c[0] == '#' && std::all_of(c.begin() + 1, c.end(), [](unsigned char x) { return isxdigit(x); })); }

// ---------------------------------------------------------------- 線材
App::Spool *App::spool_in_use() { for (auto &s : spools_) if (s.id == use_) return &s; return nullptr; }

// 只比開頭的英文字母：PLA+、PLA Silk 都算 PLA；檔案或線材沒寫種類就不比
bool App::same_material(const std::string &a, const std::string &b) {
  auto key = [](const std::string &s) { std::string o; for (unsigned char c : s) { if (!isalpha(c)) break; o += (char)toupper(c); } return o; };
  const std::string x = key(a), y = key(b);
  return x.empty() || y.empty() || x == y;
}

void App::charge(double used) {
  const double d = used - job_.charged;
  if (d <= 0 || unread(SPOOLS)) return;
  job_.charged = (float)used;
  if (Spool *s = spool_in_use()) { s->left = std::max(0.0, s->left - d); job_.paid += (float)(d * s->price / 1000); }
  paid_.id = job_.id; paid_.size = job_.size; paid_.sfn = job_.sfn; paid_.charged = job_.charged; paid_.paid = job_.paid; spool_dirty_ = true;
}
bool App::can_settle(const PState &s) const {
  if (!job_.active) return s.job == Job::Idle || !job_known_;
  return !find_pending_ && (!job_.meta || (s.job_id == job_.id && s.size));
}
void App::charge_so_far() {
  const PState s = pr.state();
  if (job_.active && job_.meta && s.job_id == job_.id && s.size) charge(grams_of(*job_.meta) * std::min(1.0, (double)s.pos / s.size));
}
// 標準模式的印表機不給列印編號，重開後會換一個：檔案、大小都相同，而且沒有比結清的地方更前面，才當成同一次
bool App::adopt_paid(const PState &s) {         // 需持有 m_
  if (!(paid_.charged > 0)) return true;
  const bool same = paid_.id == job_.id || (find_restored_ && s.link == Link::Std && job_.exact && job_.meta && paid_.sfn == job_.sfn && paid_.size == job_.size && s.size && grams_of(*job_.meta) * s.pos / s.size >= paid_.charged - .5);
  if (same) { job_.charged = (float)paid_.charged; job_.paid = (float)paid_.paid; if (paid_.id != job_.id) { paid_.id = job_.id; spool_dirty_ = true; } }
  else { paid_ = Paid(); spool_dirty_ = true; }
  return same;
}

std::string App::spools_str() const {
  std::string o = fmtf("{\"use\":%u,\"list\":[", (unsigned)use_);
  for (size_t i = 0; i < spools_.size(); i++) {
    const Spool &s = spools_[i];
    o += fmtf("%s{\"id\":%u,\"left\":%.1f,\"price\":%.2f,\"name\":", i ? "," : "", (unsigned)s.id, s.left, s.price) + jstr(s.name) + ",\"material\":" + jstr(s.material) + ",\"color\":" + jstr(s.color) + "}";
  }
  return o + "]}";
}
std::string App::queue_str() const {
  std::string o = "[";
  for (size_t i = 0; i < queue_.size(); i++) o += fmtf("%s{\"id\":%u,\"size\":%u,\"file\":", i ? "," : "", (unsigned)queue_[i].id, (unsigned)queue_[i].size) + jstr(queue_[i].sfn) + ",\"name\":" + jstr(queue_[i].name) + "}";
  return o + "]";
}
std::string App::spools_json() { std::lock_guard<std::mutex> l(m_); std::string o = spools_str(); if (unread(SPOOLS)) o.insert(1, "\"ready\":false,"); return o; }
std::string App::queue_json() { std::lock_guard<std::mutex> l(m_); return queue_str(); }
std::string App::stats_json() {
  std::lock_guard<std::mutex> l(m_);
  std::string o = stats_str(stats_); o.pop_back();
  return o + fmtf(",\"every\":[%d,%d,%d],\"cur\":", cfg_.svc_h[0], cfg_.svc_h[1], cfg_.svc_h[2]) + jstr(cfg_.cur) + "}";
}

uint32_t App::new_id() {                        // 需持有 m_
  for (;;) {
    uint32_t v = 0; plat.random((uint8_t *)&v, sizeof v); v &= 0x7FFFFFFF;
    if (v && std::none_of(spools_.begin(), spools_.end(), [&](const Spool &s) { return s.id == v; }) && std::none_of(queue_.begin(), queue_.end(), [&](const Queued &q) { return q.id == v; })) return v;
  }
}
void App::load_spools(const cJSON *o) {         // 需持有 m_。o 空的：還沒有這個檔案
  if (!o) { if (old_spool_ >= 0) { Spool s; s.id = use_ = new_id(); s.left = old_spool_; spools_.push_back(s); spool_dirty_ = true; } return; }      // 舊版只記一捲：搬過來
  for (const cJSON *e = cJSON_GetObjectItemCaseSensitive(o, "list")->child; e && spools_.size() < MAX_SPOOLS; e = e->next) {
    Spool s; s.id = (uint32_t)jn(e, "id", 0); s.name = js(e, "name"); s.material = js(e, "material"); s.color = js(e, "color"); s.left = std::max(0.0, jn(e, "left", 0)); s.price = std::max(0.0, jn(e, "price", 0));
    if (s.id) spools_.push_back(s);
  }
  use_ = (uint32_t)jn(o, "use", 0); if (!spool_in_use()) use_ = 0;
  if (const cJSON *j = cJSON_GetObjectItemCaseSensitive(o, "job")) { paid_.id = (uint32_t)jn(j, "id", 0); paid_.size = (uint32_t)jn(j, "size", 0); paid_.sfn = js(j, "file"); paid_.charged = std::max(0.0, jn(j, "charged", 0)); paid_.paid = std::max(0.0, jn(j, "paid", 0)); }
  if (job_.active && !find_pending_) adopt_paid(pr.state());      // 讀到之前就認出這次列印了
}
void App::load_queue(const cJSON *o) {
  for (const cJSON *e = o ? o->child : nullptr; e && queue_.size() < MAX_QUEUE; e = e->next) { const Queued q = {(uint32_t)jn(e, "id", 0), js(e, "file"), js(e, "name"), (uint32_t)jn(e, "size", 0)}; if (q.id) queue_.push_back(q); }
  queue_rev_++;
}

// ---------------------------------------------------------------- 保養
void App::wear(uint32_t secs, bool E) {
  static const char *N[][2] = {{"光軸上油", "oil the rods"}, {"檢查皮帶", "check the belts"}, {"檢查或更換噴嘴", "check or replace the nozzle"}};
  std::string due;
  for (int i = 0; i < 3; i++) {
    const double old = stats_.svc[i].secs, at = cfg_.svc_h[i] * 3600.0; stats_.svc[i].secs += secs;
    if (at > 0 && old < at && old + secs >= at) due += (due.empty() ? "" : E ? ", " : "、") + std::string(N[i][E]);      // 剛好跨過的那一次才通知
  }
  if (!due.empty() && cfg_.svc_on) notice(E ? "Maintenance due" : "該保養了", due, false);
}

// ---------------------------------------------------------------- 第一層
void App::first_layer(const PState &s) {
  std::lock_guard<std::mutex> l(m_);
  if (!job_.active || !job_.meta || job_.first == 2 || s.job != Job::Printing || s.job_id != job_.id || job_.meta->layers.size() < 2) return;
  if (test_file(job_.sfn)) { job_.first = 2; return; }
  if (job_layer(job_, s) <= 0) { job_.first = 1; return; }
  const bool seen = job_.first == 1; job_.first = 2;      // 接手時已經超過第一層：不通知
  if (!seen || !cfg_.first_on) return;
  const bool E = cfg_.lang == "en"; const std::string n = job_.name.substr(0, job_.name.rfind('.'));
  notice(E ? "First layer done" : "第一層印好了", n + (E ? ". Check that it is sticking to the bed" : "。請看一下有沒有黏好"), false, true);
}

// ---------------------------------------------------------------- 佇列
// 不會自己開始：上一件還在床上，再印就會撞到。每一次都要有人確認床面已清空才會走到這裡
void App::queue_drop(uint32_t id) {              // 需持有 m_
  for (auto i = queue_.begin(); i != queue_.end(); ++i) if (i->id == id) { queue_.erase(i); queue_dirty_ = true; queue_rev_++; return; }
}
void App::queue_settle() {                      // 需持有 flow_ 和 m_。印表機後來回答了：開始了才移除，沒有開始就留在佇列裡
  if (!queue_wait_) return;
  const auto r = pr.late_start(); if (r == Printer::Late::Waiting) return;
  if (r == Printer::Late::Started) queue_drop(queue_wait_);
  queue_wait_ = 0; queue_rev_++;
}
void App::queue_taken() {                       // 需持有 m_
  if (!queue_wait_) return;
  auto i = std::find_if(queue_.begin(), queue_.end(), [&](const Queued &q) { return q.id == queue_wait_; });
  if (i != queue_.end() && i->size == job_.size && lower(i->sfn) == lower(job_.sfn)) { queue_.erase(i); queue_dirty_ = true; }
  queue_wait_ = 0; queue_rev_++;
}
OpResult App::queue_start(uint32_t id, const std::string &file, uint32_t size) {      // file、size：使用者按下時看到的
  Queued q; bool found = false;
  { std::lock_guard<std::mutex> l(m_); for (auto &x : queue_) if (x.id == id) { q = x; found = true; } }
  if (!found) return {false, "這個檔案已經不在佇列裡"};
  if (q.sfn.empty()) return {false, "這個檔案已經換過或刪除，請從佇列移除，再重新加入"};
  if (q.sfn != file || q.size != size) return {false, "佇列裡的這個檔案已經換過了，請看最新的畫面"};
  OpResult r = start_file(q.sfn, q.size, id);
  if (r.pending) return r;                       // 知道有沒有真的開始之後，才決定要不要移除
  if (r.ok) {
    std::lock_guard<std::mutex> l(m_);
    queue_drop(id);
  }
  if (r.ok && !flush_now()) r.msg += UNSAVED;
  return r;
}

// 帶了欄位但型別不對：不能當成沒帶，否則會動到別的項目
static bool fields_ok(const cJSON *b) {
  for (const char *k : {"id", "left", "price", "size"}) if (const cJSON *v = cJSON_GetObjectItemCaseSensitive(b, k)) if (!cJSON_IsNumber(v) || !std::isfinite(v->valuedouble)) return false;
  for (const char *k : {"id", "size"}) if (const double v = jn(b, k, 0); v < 0 || v > 4294967295.0 || v != std::floor(v)) return false;
  for (const char *k : {"name", "material", "color", "item", "file"}) if (const cJSON *v = cJSON_GetObjectItemCaseSensitive(b, k)) if (!cJSON_IsString(v)) return false;
  const cJSON *u = cJSON_GetObjectItemCaseSensitive(b, "use"); return !u || cJSON_IsBool(u);
}
bool App::stock_op(const std::string &op, const cJSON *b, OpResult &r) {
  const bool sp = op == "spool_restore" || op == "spool_save" || op == "spool_use" || op == "spool_del", qu = op == "queue_add" || op == "queue_del" || op == "queue_up" || op == "queue_start";
  if (!sp && !qu && op != "serviced") return false;
  if (!fields_ok(b)) { r = {false, "資料格式不正確"}; return true; }
  if (unread(sp ? SPOOLS : qu ? QUEUE : STATS)) { r = {false, "板子一時讀不到之前的紀錄，請稍後再試"}; return true; }
  const uint32_t id = (uint32_t)jn(b, "id", 0); const PState ps = pr.state();
  static const OpResult UNSETTLED = {false, "還不知道這次列印用了多少線材，沒有更改；請等印表機連上、認出檔案之後再試"};
  auto done = [&](const char *m) { r = {true, std::string(m) + (flush_now() ? "" : UNSAVED)}; };
  if (op == "serviced") {                         // 沒說是哪一項：全部重新計時
    static const char *K[] = {"oil", "belt", "nozzle"}; const std::string k = js(b, "item");
    if (!k.empty() && std::none_of(K, K + 3, [&](const char *x) { return k == x; })) { r = {false, "沒有這個保養項目"}; return true; }
    { std::lock_guard<std::mutex> l(m_); for (int i = 0; i < 3; i++) if (k.empty() || k == K[i]) stats_.svc[i] = {0, plat.now()}; stats_dirty_ = true; }
    done("已記下這次保養"); return true;
  }
  if (op == "spool_restore") {                    // 從備份還原：全部正確、而且現在一捲都沒有，才一次放進去
    std::vector<Spool> v; int use = -1; const cJSON *L = cJSON_GetObjectItemCaseSensitive(b, "list"), *C = cJSON_GetObjectItemCaseSensitive(b, "check");
    bool good = (!C || cJSON_IsBool(C)) && cJSON_IsArray(L) && cJSON_GetArraySize(L) <= (int)MAX_SPOOLS;
    if (good) for (const cJSON *e = L->child; e && good; e = e->next) {
      const double left = jn(e, "left", -1), price = jn(e, "price", -1); const std::string color = js(e, "color", "?");
      good = cJSON_IsObject(e) && fields_ok(e) && left >= 0 && left <= 20000 && price >= 0 && price <= 1000000 && color_ok(color); if (!good) break;
      Spool n; n.left = left; n.price = price; n.color = color; n.name = clip(js(e, "name"), 60); n.material = clip(js(e, "material"), 16); if (jb(e, "use", false)) { good = use < 0; use = (int)v.size(); } v.push_back(n);      // 使用中的只能有一捲
    }
    if (!good) { r = {false, "備份檔裡的線材資料不正確"}; return true; }
    if (jb(b, "check", false)) { r = {true, ""}; return true; }
    {
      std::lock_guard<std::mutex> l(m_);
      if (!spools_.empty()) { r = {false, "已經有線材紀錄，沒有更動"}; return true; }
      if (use >= 0 && !can_settle(ps)) { r = UNSETTLED; return true; }
      for (auto &n : v) { n.id = new_id(); spools_.push_back(n); }
      if (use >= 0) { charge_so_far(); use_ = spools_[use].id; } spool_dirty_ = true;
    }
    done("已還原線材"); return true;
  }
  if (op == "spool_save") {                       // 有 id 是修改，沒有是新增。沒帶的欄位維持原樣
    const double left = jn(b, "left", -1), price = jn(b, "price", -1); std::string color = js(b, "color", "?");
    const cJSON *L = cJSON_GetObjectItemCaseSensitive(b, "left"), *P = cJSON_GetObjectItemCaseSensitive(b, "price");
    if ((L && !(left >= 0 && left <= 20000)) || (!id && !L)) { r = {false, "線材重量要在 0 到 20000 g"}; return true; }
    if (P && !(price >= 0 && price <= 1000000)) { r = {false, "線材價格不正確"}; return true; }
    if (color != "?" && !color_ok(color)) { r = {false, "顏色不正確"}; return true; }
    {
      std::lock_guard<std::mutex> l(m_);
      Spool *s = nullptr; for (auto &x : spools_) if (x.id == id) s = &x;
      if (cJSON_HasObjectItem(b, "id") && !s) { r = {false, "找不到這捲線材"}; return true; }
      const bool swap = !id && jb(b, "use", false), used = s && s->id == use_ && (L || P);
      if ((swap || used) && !can_settle(ps)) { r = UNSETTLED; return true; }
      if (!id) {
        if (spools_.size() >= MAX_SPOOLS) { r = {false, "最多記 20 捲線材，請先刪掉用完的"}; return true; }
        Spool n; n.id = new_id(); spools_.push_back(n); s = &spools_.back();
      }
      if (used) charge_so_far();      // 印到一半改重量或價格：之前用掉的先用舊的算
      if (L) s->left = left;
      if (P) s->price = price;
      if (cJSON_HasObjectItem(b, "name")) s->name = clip(js(b, "name"), 60);
      if (cJSON_HasObjectItem(b, "material")) s->material = clip(js(b, "material"), 16);
      if (color != "?") s->color = color;
      if (swap) { charge_so_far(); use_ = s->id; }
      spool_dirty_ = true;
    }
    done("已儲存這捲線材"); return true;
  }
  if (op == "spool_use" || op == "spool_del") {      // spool_use 的 id 0：不記在任何一捲
    const bool del = op == "spool_del";
    {
      std::lock_guard<std::mutex> l(m_);
      auto i = std::find_if(spools_.begin(), spools_.end(), [&](const Spool &s) { return s.id == id; });
      if (i == spools_.end() && (del || id || !cJSON_HasObjectItem(b, "id"))) { r = {false, "找不到這捲線材"}; return true; }
      if (del ? id == use_ : id != use_) { if (!can_settle(ps)) { r = UNSETTLED; return true; } charge_so_far(); }
      if (!del) use_ = id; else { spools_.erase(i); if (id == use_) use_ = 0; }
      spool_dirty_ = true;
    }
    done(del ? "已刪除這捲線材" : id ? "已換成這捲線材" : "用量不會記在任何一捲"); return true;
  }
  if (op == "queue_add") {
    const std::string f = js(b, "file"), sfn = f.substr(std::min(f.size(), f.find_first_not_of('/'))); const double z = jn(b, "size", 0); std::string name;
    if (!valid_sfn(sfn) || !(z >= 1 && z <= 4294967295.0)) { r = {false, "檔名不正確"}; return true; }
    if (test_file(sfn)) { r = {false, "這是校正用的測試件，不能加入佇列"}; return true; }
    find_meta(sfn, (uint32_t)z, &name);
    {
      std::lock_guard<std::mutex> l(m_);
      if (up_.active) { r = {false, "正在傳檔，請等傳完再加入佇列"}; return true; }      // 傳的可能就是同一個檔案，舊的正要換掉
      if (left_bad_ || no_print(sfn)) { r = {false, "這個檔案沒有傳完，不能列印"}; return true; }
      if (queue_.size() >= MAX_QUEUE) { r = {false, "佇列最多 20 個檔案"}; return true; }
      if (name.empty()) for (auto &x : files_) if (x.sfn == sfn) name = x.name;
      queue_.push_back({new_id(), sfn, name.empty() ? sfn : name, (uint32_t)z}); queue_dirty_ = true; queue_rev_++;
    }
    done("已加入佇列"); return true;
  }
  if (op == "queue_del" || op == "queue_up") {
    const bool del = op == "queue_del";
    {
      std::lock_guard<std::mutex> l(m_);
      auto i = std::find_if(queue_.begin(), queue_.end(), [&](const Queued &q) { return q.id == id; });
      if (i == queue_.end()) { r = {false, "這個檔案已經不在佇列裡"}; return true; }
      if (del) queue_.erase(i); else if (i != queue_.begin()) std::iter_swap(i, i - 1);
      queue_dirty_ = true; queue_rev_++;
    }
    done(del ? "已從佇列移除" : "已往前移"); return true;
  }
  r = queue_start(id, js(b, "file"), (uint32_t)jn(b, "size", 0)); return true;
}

} // namespace xlb
