/* ============================================================
   UI 逻辑
   ============================================================ */
const LS_KEY = "videopro-interview-v1";
let STATE = { idx: 0, answers: {}, graded: {}, mode: "practice", order: [] };
// QUESTIONS 由前方的数据块提供（var QUESTIONS = [...]），此处不再重复声明
const $ = function(s){ return document.querySelector(s); };

function toast(msg){
  const t = $("#toast");
  t.textContent = msg;
  t.classList.add("on");
  clearTimeout(t._tm);
  t._tm = setTimeout(function(){ t.classList.remove("on"); }, 2200);
}
function esc(s){
  return String(s == null ? "" : s).replace(/[&<>"']/g, function(c){
    return {"&":"&amp;","<":"&lt;",">":"&gt;",'"':"&quot;","'":"&#39;"}[c];
  });
}
function save(){
  try{
    localStorage.setItem(LS_KEY, JSON.stringify({
      answers: STATE.answers, graded: STATE.graded, idx: STATE.idx, mode: STATE.mode
    }));
  }catch(e){}
}
function load(){
  try{
    const raw = localStorage.getItem(LS_KEY);
    if(!raw) return;
    const d = JSON.parse(raw);
    STATE.answers = d.answers || {};
    STATE.graded = d.graded || {};
    if(typeof d.idx === "number") STATE.idx = d.idx;
    if(d.mode) STATE.mode = d.mode;
  }catch(e){}
}

const CAT_LIST = ["基础理解","模块与流程","关键技术","排障与优化","架构设计","综合追问"];
const LV_NAME = {1:"L1 基础理解",2:"L2 深入应用",3:"L3 原理与取舍"};

function buildFilters(){
  const sel = $("#selCat");
  CAT_LIST.forEach(function(c){
    const o = document.createElement("option");
    o.value = c; o.textContent = c; sel.appendChild(o);
  });
}
function computeOrder(){
  let list = QUESTIONS.filter(function(q){
    const c = $("#selCat").value, l = $("#selLevel").value;
    if(c && q.cat !== c) return false;
    if(l && String(q.level) !== l) return false;
    return true;
  });
  if($("#chkShuffle").checked){
    for(let i=list.length-1;i>0;i--){
      const j = Math.floor(Math.random()*(i+1));
      const t = list[i]; list[i] = list[j]; list[j] = t;
    }
  }
  STATE.order = list.map(function(q){ return q.id; });
}
function currentQ(){
  const id = STATE.order[STATE.idx];
  return QUESTIONS.find(function(q){ return q.id === id; });
}

function renderNav(){
  const box = $("#navList");
  box.innerHTML = "";
  STATE.order.forEach(function(id, i){
    const q = QUESTIONS.find(function(x){ return x.id === id; });
    const el = document.createElement("div");
    el.className = "navitem" + (i === STATE.idx ? " cur" : "");
    const g = STATE.graded[id];
    const dotCls = g ? (g.total >= 70 ? "graded" : "partial") : "";
    el.innerHTML = '<span class="id">' + esc(id) + '</span><span class="dot ' + dotCls + '"></span><span class="t">' + esc(q.title) + '</span>';
    el.onclick = function(){ STATE.idx = i; save(); render(); };
    box.appendChild(el);
  });
}
function renderStats(){
  const graded = STATE.order.filter(function(id){ return STATE.graded[id]; });
  const total = graded.length;
  const avg = total ? Math.round(graded.reduce(function(a,id){ return a + STATE.graded[id].total; }, 0) / total) : 0;
  const answered = STATE.order.filter(function(id){ return (STATE.answers[id] || "").trim().length > 0; }).length;
  let cats = "";
  CAT_LIST.forEach(function(c){
    const ids = STATE.order.filter(function(id){ return QUESTIONS.find(function(q){ return q.id === id; }).cat === c; });
    const g = ids.filter(function(id){ return STATE.graded[id]; }).length;
    cats += '<div style="display:flex;justify-content:space-between;padding:2px 0"><span>' + c + '</span><span class="muted">' + g + '/' + ids.length + '</span></div>';
  });
  $("#statBox").innerHTML =
    '<div style="display:flex;justify-content:space-between"><span>已作答</span><b>' + answered + '/' + STATE.order.length + '</b></div>' +
    '<div style="display:flex;justify-content:space-between"><span>已判分</span><b>' + total + '/' + STATE.order.length + '</b></div>' +
    '<div style="display:flex;justify-content:space-between;margin-bottom:8px"><span>平均分</span><b>' + avg + '</b></div>' +
    '<div style="border-top:1px solid var(--line);padding-top:6px">' + cats + '</div>';
}

function render(){
  const q = currentQ();
  if(!q){ $("#qTitle").textContent = "没有符合条件的题目"; return; }
  $("#qPos").textContent = "第 " + (STATE.idx + 1) + " / " + STATE.order.length + " 题";
  $("#qCat").textContent = q.cat;
  $("#qLv").textContent = LV_NAME[q.level];
  const graded = !!STATE.graded[q.id];
  const st = $("#qStatus");
  if(graded) st.innerHTML = '<span class="tag green">已判分 ' + STATE.graded[q.id].total + '</span>';
  else if((STATE.answers[q.id] || "").trim()) st.innerHTML = '<span class="tag amber">已作答</span>';
  else st.innerHTML = '<span class="tag">未作答</span>';
  $("#qTitle").textContent = q.title;
  $("#qFollow").innerHTML = '<b>可能追问：</b>' + q.followups.map(function(f){ return esc(f); }).join("　·　");
  const ta = $("#answer");
  if(document.activeElement !== ta) ta.value = STATE.answers[q.id] || "";
  updateWordCount();
  $("#progBar").style.width = (STATE.order.length ? ((STATE.idx + 1) / STATE.order.length * 100) : 0) + "%";
  $("#btnPrev").disabled = STATE.idx <= 0;
  $("#btnNext").disabled = STATE.idx >= STATE.order.length - 1;
  if(graded) showResult(q, STATE.graded[q.id]);
  else $("#resultCard").style.display = "none";
  renderNav();
  renderStats();
}
function updateWordCount(){
  const t = ($("#answer").value || "").replace(/\s/g, "").length;
  $("#wordCount").textContent = t + " 字";
}

function renderKP(q, g){
  const box = $("#kpList");
  box.innerHTML = "";
  q.keypoints.forEach(function(kp, i){
    const r = g.results[i];
    const el = document.createElement("div");
    el.className = "kp " + (r.hit ? "hit" : "miss");
    const label = r.hit ? "命中" : (r.matched > 0 ? "部分 " + r.matched + "/" + r.total : "未覆盖");
    el.innerHTML = '<span class="w">' + (r.hit ? "✓" : (r.matched > 0 ? "~" : "✗")) + '</span>' +
      '<span class="t"><b>' + esc((kp.must || []).join(" + ")) + '</b>' +
      '<i>' + esc(kp.tip || "") + " — " + label + '</i></span>';
    box.appendChild(el);
  });
}

function showResult(q, g){
  $("#resultCard").style.display = "";
  const ring = $("#scoreRing");
  ring.textContent = g.total;
  ring.className = "ring " + (g.total >= 85 ? "ok" : g.total >= 50 ? "mid" : "bad");
  $("#sCover").textContent = g.cover;
  $("#sComp").textContent = g.comp;
  $("#sAcc").textContent = g.acc;
  $("#refText").textContent = q.ref;

  const missed = q.keypoints.filter(function(kp, i){ return !g.results[i].hit; });
  const partial = q.keypoints.filter(function(kp, i){ return !g.results[i].hit && g.results[i].matched > 0; });
  let html = "";

  html += '<div class="sec info"><h3>得分理由</h3><p>要点覆盖 <b>' + g.cover + '/60</b>：命中 ' + g.hits + '/' + q.keypoints.length + ' 个关键点' +
    (partial.length ? '，另有 ' + partial.length + ' 个部分命中' : '') + '。表达完整 <b>' + g.comp + '/20</b>（作答 ' + g.len + ' 字' +
    (g.len < 25 ? '，偏短，完整度受限' : '') + '）。准确无误 <b>' + g.acc + '/20</b>：' +
    (g.penalties.length ? '检出 ' + g.penalties.length + ' 处与事实不符的表述' : '未检出事实性偏差') +
    (g.bonusHits.length ? '；命中 ' + g.bonusHits.length + ' 处进阶认知表述' : '') + '。</p></div>';

  const hitTips = q.keypoints.filter(function(kp, i){ return g.results[i].hit; }).map(function(kp){ return kp.tip; }).filter(Boolean);
  if(hitTips.length){
    html += '<div class="sec good"><h3>回答中的亮点</h3><ul>' + hitTips.map(function(t){ return "<li>" + esc(t) + "</li>"; }).join("") + "</ul></div>";
  }else{
    html += '<div class="sec warn"><h3>回答中的亮点</h3><p>本次作答尚未覆盖任何关键点。建议先通读参考答案，按「为什么这样设计 / 代价是什么 / 有什么风险」三问组织语言。</p></div>';
  }

  if(missed.length){
    html += '<div class="sec bad"><h3>遗漏或不准确之处</h3><ul>' + missed.map(function(kp){
      return '<li><b>' + esc((kp.must || []).join(" + ")) + '</b> — ' + esc(kp.tip || "") + "</li>";
    }).join("") + "</ul></div>";
  }else{
    html += '<div class="sec good"><h3>遗漏或不准确之处</h3><p>关键点全部覆盖。</p></div>';
  }

  if(g.penalties.length){
    html += '<div class="sec bad"><h3>事实性偏差（需要修正）</h3><ul>' + g.penalties.map(function(p){ return "<li>" + esc(p) + "</li>"; }).join("") + "</ul></div>";
  }

  const blind = q.blind || "（本题无特别标注）";
  const pending = (q.pending && q.pending.length) ? '<p style="margin-top:6px"><b>本题含「待确认」信息：</b>' + q.pending.map(function(p){ return esc(p); }).join("；") + "。面试中建议说明这是需要现场确认的信息，不要编造。</p>" : "";
  html += '<div class="sec warn"><h3>知识盲区</h3><p>' + esc(blind) + "</p>" + pending + "</div>";

  const adv = [];
  if(g.len < 60) adv.push("作答过短：面试中这类题建议用「结论 → 原因 → 代价 → 改进」四段式，控制在 150 字以上。");
  if(g.cover < 45) adv.push("关键点缺口较大：优先补上上面「遗漏」列表里权重最高的两三条，其余可接受不完整。");
  if(g.penalties.length) adv.push("存在与代码事实不符的表述，这比没提到更危险——面试官会顺着追问。务必以仓库实际行为为准。");
  if(g.acc < 14) adv.push("准确性失分较多：说明结论没有落到具体机制上。补上文件名/函数名/参数值会显著提升可信度。");
  if(g.comp < 12) adv.push("表达完整度一般：多用因果连接词把机制串起来，体现的是「理解」而不是「罗列」。");
  if(!adv.length) adv.push("本题作答完整。建议把参考答案里的机制细节复述一遍，并准备一个真实踩坑的案例来佐证。");
  html += '<div class="sec info"><h3>改进建议</h3><ul>' + adv.map(function(a){ return "<li>" + esc(a) + "</li>"; }).join("") + "</ul></div>";

  if(q.todo && q.todo.length){
    html += '<div class="sec ref"><h3>推荐补充内容</h3><ul>' + q.todo.map(function(t){ return "<li>" + esc(t) + "</li>"; }).join("") + "</ul></div>";
  }
  html += '<div class="sec"><h3>优秀回答应覆盖的关键点</h3><p>' + esc(q.highlight) + "</p></div>";

  $("#resultBody").innerHTML = html;
  renderKP(q, g);
}

function doGrade(){
  const q = currentQ();
  if(!q) return;
  const ans = $("#answer").value || "";
  if(ans.trim().length < 8){ toast("回答太短，至少写几个字再判分"); return; }
  STATE.answers[q.id] = ans;
  const g = grade(q, ans);
  STATE.graded[q.id] = g;
  save();
  showResult(q, g);
  renderNav();
  renderStats();
  toast("已判分：" + g.total + " 分（" + g.level + "）");
}
function clearAnswer(){
  const q = currentQ();
  if(!q) return;
  if(!confirm("清空本题作答？此操作不可撤销。")) return;
  STATE.answers[q.id] = "";
  delete STATE.graded[q.id];
  $("#answer").value = "";
  $("#resultCard").style.display = "none";
  save(); render();
  toast("已清空，可重新作答");
}
function goto(delta){
  const n = STATE.idx + delta;
  if(n < 0 || n >= STATE.order.length) return;
  STATE.idx = n; save(); render();
  window.scrollTo({top:0, behavior:"smooth"});
}
function restart(){
  if(!confirm("重新开始将清空所有作答与判分记录，确定？")) return;
  STATE.answers = {}; STATE.graded = {}; STATE.idx = 0;
  try{ localStorage.removeItem(LS_KEY); }catch(e){}
  buildOrderAndRender();
  toast("已重新开始");
}
function buildOrderAndRender(){
  computeOrder();
  if(STATE.idx >= STATE.order.length) STATE.idx = 0;
  render();
}

/* ---------- 报告 ---------- */
function buildReport(){
  const graded = STATE.order.map(function(id){ return STATE.graded[id]; }).filter(Boolean);
  const ids = STATE.order.filter(function(id){ return STATE.graded[id]; });
  if(!graded.length){ toast("还没有已判分的题目"); return; }
  const total = graded.length;
  const avg = Math.round(graded.reduce(function(a,g){ return a + g.total; }, 0) / total);
  const cov = Math.round(graded.reduce(function(a,g){ return a + g.cover; }, 0) / total);
  const cmp = Math.round(graded.reduce(function(a,g){ return a + g.comp; }, 0) / total);
  const acc = Math.round(graded.reduce(function(a,g){ return a + g.acc; }, 0) / total);
  const level = avg >= 85 ? "优秀" : avg >= 70 ? "良好" : avg >= 50 ? "合格" : "待加强";

  const catStats = [];
  CAT_LIST.forEach(function(c){
    const g = graded.filter(function(x, i){ return QUESTIONS.find(function(q){ return q.id === ids[i]; }).cat === c; });
    if(!g.length) return;
    catStats.push({cat:c, n:g.length, avg:Math.round(g.reduce(function(a,x){ return a + x.total; }, 0) / g.length)});
  });
  const weak = catStats.slice().sort(function(a,b){ return a.avg - b.avg; });
  const strong = catStats.filter(function(x){ return x.avg >= 85; });

  const allPen = [];
  ids.forEach(function(id, i){ graded[i].penalties.forEach(function(p){ allPen.push({id:id, p:p}); }); });

  let h = '<h2>面试报告</h2>';
  h += '<div class="scorebox"><div class="ring ' + (avg >= 85 ? "ok" : avg >= 50 ? "mid" : "bad") + '">' + avg + '</div><div class="subscores">' +
       '<div class="sub"><b>' + total + '/' + STATE.order.length + '</b><span>已判分题数</span></div>' +
       '<div class="sub"><b>' + cov + '/60</b><span>平均要点覆盖</span></div>' +
       '<div class="sub"><b>' + cmp + '/20</b><span>平均表达完整</span></div>' +
       '<div class="sub"><b>' + acc + '/20</b><span>平均准确无误</span></div>' +
       '<div class="sub"><b>' + level + '</b><span>整体评级</span></div></div></div>';

  h += '<h3 style="font-size:15px;margin:16px 0 8px">分类得分</h3><table><tr><th>类别</th><th>题数</th><th>平均分</th><th>评价</th></tr>';
  catStats.forEach(function(r){
    h += '<tr><td>' + r.cat + '</td><td>' + r.n + '</td><td>' + r.avg + '</td><td>' +
         (r.avg >= 85 ? "强项" : r.avg >= 70 ? "基本掌握" : r.avg >= 50 ? "需补强" : "优先补强") + "</td></tr>";
  });
  h += "</table>";

  h += '<h3 style="font-size:15px;margin:16px 0 8px">逐题评价</h3>';
  ids.forEach(function(id, i){
    const q = QUESTIONS.find(function(x){ return x.id === id; });
    const g = graded[i];
    const missed = q.keypoints.filter(function(kp, j){ return !g.results[j].hit; });
    h += '<div class="sec ' + (g.total >= 85 ? "good" : g.total >= 70 ? "info" : g.total >= 50 ? "warn" : "bad") + '" style="margin-bottom:8px">';
    h += '<h3>' + esc(id + " " + q.title) + " — " + g.total + " 分（" + g.level + "）</h3>";
    h += '<p class="small muted">覆盖 ' + g.cover + '/60 · 完整 ' + g.comp + '/20 · 准确 ' + g.acc + '/20 · 命中 ' + g.hits + '/' + q.keypoints.length + " 关键点</p>";
    if(g.penalties.length) h += '<p><b>需修正：</b>' + g.penalties.map(esc).join("；") + "</p>";
    if(missed.length) h += '<p><b>未覆盖：</b>' + missed.map(function(kp){ return esc((kp.must || []).join("+")); }).join("、") + "</p>";
    h += "</div>";
  });

  h += '<h3 style="font-size:15px;margin:16px 0 8px">整体评价</h3>';
  const overall = [];
  overall.push("本次共判分 " + total + " 题，平均 " + avg + " 分，评级「" + level + "」。");
  if(weak.length && weak[0].avg < 70) overall.push("最薄弱类别是「" + weak[0].cat + "」（平均 " + weak[0].avg + " 分），建议优先复习该类题目对应的源码位置。");
  if(strong.length) overall.push("强项在「" + strong.map(function(x){ return x.cat + "（" + x.avg + "）"; }).join("、") + "」，面试中可作为主动展开的话题。");
  if(cov < 45) overall.push("要点覆盖整体偏低，回答容易停在结论层而缺少机制细节——面试官最看重的是「为什么这样设计、代价是什么」。");
  if(allPen.length) overall.push("共检出 " + allPen.length + " 处与代码事实不符的表述。事实性错误比『没提到』更危险，建议优先订正。");
  if(acc < 14) overall.push("准确性分项偏低，说明结论没有落到具体机制上；答题时带上文件名、函数名、参数值会明显提升可信度。");
  if(!allPen.length && cov >= 45) overall.push("未检出事实性偏差，答案与仓库实际行为一致，这一点在面试中是重要加分项。");
  h += '<div class="sec info"><p>' + overall.map(esc).join("</p><p>") + "</p></div>";

  h += '<h3 style="font-size:15px;margin:16px 0 8px">后续学习建议</h3><ol>';
  const sug = [];
  if(weak.length) sug.push("优先补强「" + weak[0].cat + "」类题目：先读对应源码文件，再重做该类全部题目。");
  sug.push("把每题未覆盖的关键点抄成一张清单，标注对应文件与行号，作为下一轮复习的索引。");
  sug.push("对每道答错的题，练习用「结论 → 原因 → 代价 → 取舍 → 改进」五段式口述一遍，控制在 2 分钟内。");
  sug.push("准备 2-3 个真实踩坑案例（如目录权限导致 exit=0 却判失败、QThread 销毁时仍在运行、增量扫描误报），用来说明你的排查能力。");
  sug.push("把所有「待确认」项列成清单，面试前用实际部署环境核实，不要凭印象作答。");
  if(allPen.length) sug.push("把本次 " + allPen.length + " 处事实性偏差逐条订正，并写清正确机制来自哪个文件。");
  sug.push("复习完整架构图，沿「登录鉴权 / 点播播放 / 上传转码 / 直播推流」四条链路各讲一遍，控制在 3 分钟。");
  sug.forEach(function(s){ h += "<li>" + esc(s) + "</li>"; });
  h += "</ol>";

  $("#reportBody").innerHTML = h;
  $("#reportModal").classList.add("on");
}

function reportMarkdown(){
  const graded = STATE.order.map(function(id){ return STATE.graded[id]; }).filter(Boolean);
  const ids = STATE.order.filter(function(id){ return STATE.graded[id]; });
  if(!graded.length) return "";
  const avg = Math.round(graded.reduce(function(a,g){ return a + g.total; }, 0) / graded.length);
  const level = avg >= 85 ? "优秀" : avg >= 70 ? "良好" : avg >= 50 ? "合格" : "待加强";
  const NL = "\n";
  let m = "# VideoPro 项目面试报告" + NL + NL;
  m += "- 判分题数：" + graded.length + "/" + STATE.order.length + NL;
  m += "- 平均分：" + avg + "（" + level + "）" + NL;
  m += "- 平均要点覆盖：" + Math.round(graded.reduce(function(a,g){ return a + g.cover; }, 0) / graded.length) + "/60" + NL;
  m += "- 平均表达完整：" + Math.round(graded.reduce(function(a,g){ return a + g.comp; }, 0) / graded.length) + "/20" + NL;
  m += "- 平均准确无误：" + Math.round(graded.reduce(function(a,g){ return a + g.acc; }, 0) / graded.length) + "/20" + NL + NL;
  m += "## 逐题评价" + NL + NL;
  ids.forEach(function(id, i){
    const q = QUESTIONS.find(function(x){ return x.id === id; });
    const g = graded[i];
    const missed = q.keypoints.filter(function(kp, j){ return !g.results[j].hit; });
    m += "### " + id + " " + q.title + " — " + g.total + " 分（" + g.level + "）" + NL + NL;
    m += "- 覆盖 " + g.cover + "/60 · 完整 " + g.comp + "/20 · 准确 " + g.acc + "/20 · 命中 " + g.hits + "/" + q.keypoints.length + " 关键点" + NL;
    if(g.penalties.length) m += "- 需修正：" + g.penalties.join("；") + NL;
    if(missed.length) m += "- 未覆盖：" + missed.map(function(kp){ return (kp.must || []).join("+"); }).join("、") + NL;
    m += NL;
  });
  return m;
}

/* ---------- 绑定 ---------- */
function init(){
  buildFilters();
  load();
  $("#selMode").value = STATE.mode;
  $("#selCat").addEventListener("change", buildOrderAndRender);
  $("#selLevel").addEventListener("change", buildOrderAndRender);
  $("#chkShuffle").addEventListener("change", buildOrderAndRender);
  $("#selMode").addEventListener("change", function(e){
    STATE.mode = e.target.value; save();
    toast(STATE.mode === "exam" ? "已进入面试模式，答完全部题目后点「生成报告」" : "已切换到练习模式");
  });
  $("#btnPrev").addEventListener("click", function(){ goto(-1); });
  $("#btnNext").addEventListener("click", function(){ goto(1); });
  $("#btnGrade").addEventListener("click", doGrade);
  $("#btnClear").addEventListener("click", clearAnswer);
  $("#btnRestart").addEventListener("click", restart);
  $("#btnReport").addEventListener("click", buildReport);
  $("#btnRules").addEventListener("click", function(){ $("#rulesModal").classList.add("on"); });
  $("#rulesClose").addEventListener("click", function(){ $("#rulesModal").classList.remove("on"); });
  $("#rulesOk").addEventListener("click", function(){ $("#rulesModal").classList.remove("on"); });
  $("#reportClose").addEventListener("click", function(){ $("#reportModal").classList.remove("on"); });
  $("#reportPrint").addEventListener("click", function(){ window.print(); });
  $("#reportCopy").addEventListener("click", function(){
    const md = reportMarkdown();
    if(!md){ toast("还没有可导出的内容"); return; }
    if(navigator.clipboard && navigator.clipboard.writeText){
      navigator.clipboard.writeText(md).then(function(){ toast("已复制为 Markdown"); }, function(){ toast("复制失败，请用下载"); });
    }else{ toast("当前环境不支持剪贴板，请用下载"); }
  });
  $("#reportDownload").addEventListener("click", function(){
    const md = reportMarkdown();
    if(!md){ toast("还没有可导出的内容"); return; }
    const blob = new Blob([md], {type:"text/markdown;charset=utf-8"});
    const a = document.createElement("a");
    a.href = URL.createObjectURL(blob);
    a.download = "VideoPro-面试报告.md";
    document.body.appendChild(a);
    a.click();
    document.body.removeChild(a);
    setTimeout(function(){ URL.revokeObjectURL(a.href); }, 1000);
    toast("已下载 Markdown 报告");
  });
  $("#answer").addEventListener("input", function(){
    updateWordCount();
    const q = currentQ();
    if(q) STATE.answers[q.id] = $("#answer").value;
    save();
  });
  $("#answer").addEventListener("keydown", function(e){
    if((e.ctrlKey || e.metaKey) && e.key === "Enter"){ e.preventDefault(); doGrade(); }
  });
  $("#rulesModal").addEventListener("click", function(e){ if(e.target === $("#rulesModal")) $("#rulesModal").classList.remove("on"); });
  $("#reportModal").addEventListener("click", function(e){ if(e.target === $("#reportModal")) $("#reportModal").classList.remove("on"); });
  document.addEventListener("keydown", function(e){
    if(e.target.tagName === "TEXTAREA" || e.target.tagName === "INPUT") return;
    if(e.key === "ArrowLeft") goto(-1);
    if(e.key === "ArrowRight") goto(1);
  });
  buildOrderAndRender();
}
function boot(){
  try{ init(); }
  catch(e){
    console.error("init failed", e);
    var t=document.getElementById('qTitle');
    if(t) t.textContent = "初始化失败: " + e.message;
  }
}
if(document.readyState === "loading"){
  document.addEventListener("DOMContentLoaded", boot, {once:true});
} else {
  boot();
}
if(!document.getElementById('qTitle').textContent || document.getElementById('qTitle').textContent.indexOf("载入中")===0){
  setTimeout(function(){ if(document.querySelectorAll('#navList .navitem').length===0) boot(); }, 0);
}
