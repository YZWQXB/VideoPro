"use strict";
/* ============================================================
   VideoPro 项目面试工具 —— 评分引擎
   评分完全基于答案文本对关键点的覆盖，规则透明可复现。
   ============================================================ */
let ALIAS = {};
let AND_TABLE = {};

function initEngine(aliasJson, andTable){
  ALIAS = aliasJson || {};
  AND_TABLE = andTable || {};
}

/* ---------- 文本归一化 ---------- */
function norm(s){
  return String(s == null ? "" : s).toLowerCase()
    .replace(/\s+/g, "")
    .replace(/[，,。.；;：:！!？?（）()【】\[\]<>《》""''\x60~·、\/\\|+*=\-_]/g, "");
}

/* ---------- 概念命中 ---------- */
function conceptHit(ansNorm, concept){
  const al = ALIAS[concept];
  if(!al || !al.length){
    const v = norm(concept);
    return v.length > 0 && ansNorm.indexOf(v) >= 0;
  }
  for(let i=0;i<al.length;i++){
    const v = norm(al[i]);
    if(v.length > 0 && ansNorm.indexOf(v) >= 0) return true;
  }
  return false;
}

/* ---------- 关键点分组 ---------- */
function groupsOf(kp, qid, idx){
  const key = qid + ":" + idx;
  if(AND_TABLE[key]) return AND_TABLE[key];
  return { g: [ (kp.must || []).map(function(x){ return [x]; }) ], need: 1, tip: kp.tip };
}
function kpMatch(kp, qid, idx, ansNorm){
  const spec = groupsOf(kp, qid, idx);
  let matched = 0, got = [];
  for(let i=0;i<spec.g.length;i++){
    const g = spec.g[i];
    let hit = false;
    for(let j=0;j<g.length;j++){
      if(conceptHit(ansNorm, g[j])){ hit = true; break; }
    }
    if(hit){ matched++; got.push(g[0]); }
  }
  const full = matched >= spec.need;
  const ratio = full ? 0 : (matched > 0 ? (matched / Math.max(spec.need, matched)) * 0.5 : 0);
  return { hit: full, ratio: ratio, matched: matched, need: spec.need, total: spec.g.length, got: got, tip: spec.tip };
}

/* ---------- 结构信号 / 深度信号 ---------- */
const STRUCT = ["因为","所以","首先","其次","第一步","第二步","关键","核心","原因","导致","因此","例如","比如","区别","对比","取舍","权衡","局限","不足","改进","方案","策略","原理","本质上","换句话说","也就是说"];
const DEPTH  = ["边界条件","根因","治本","而非","饱和","负扩展","幂等","原子","定长","时序","内存炸弹","真实链路","独立进程","可回滚","单一真相源","副本漂移","既有短板","仍未闭环","未闭环","权衡","代价","口径","诚实"];

/* ---------- 常见错误表述（事实性偏差） ---------- */
const WRONG_POOL = [
  { re:"(用|基于|采用|通过)\\s*(http|https|rest)\\s*(和|\\+|加)?\\s*json\\s*(做|实现|作为|当)?\\s*(协议|接口|传输)", ids:["T01","X06","B02","M01"], note:"控制面是自研二进制分帧 + JSON body，不是 HTTP+JSON 传输层" },
  { re:"默认(rtmps|https|加密)(推流|传输|拉流)", ids:["M03","T08","B02","A01"], note:"代码读 rtmp/pushTls 默认 0，推流默认明文 RTMP:1935" },
  { re:"服务端(是|用了|采用|基于)\\s*多线程", ids:["A02","D01","D03","M01","B02"], note:"服务端是单线程事件循环，Db 只有一条连接" },
  { re:"(用|存|保存)\\s*redis\\s*(做|缓存|存)", ids:["D03","A03","B02","A01"], note:"当前实现没有 Redis，缓存是进程内会话级 token 缓存" },
  { re:"密码\\s*(明文|直接)?\\s*(存储|存库|保存在数据库)", ids:["T05","B02","X03"], note:"口令不落明文：客户端 SHA-256 摘要 + 服务端 PBKDF2 加盐" },
  { re:"(用了|基于|采用)\\s*(protobuf|thrift|grpc)\\s*(序列化|协议|传输)", ids:["T01","B02","X03"], note:"当前是 JSON body + 自研 6 字节头，protobuf 属于优化建议而非现状" },
  { re:"(已经|已)?(上线|部署|运行)(到|在)?\\s*(生产|线上|公网)", ids:["B01","X01","A03"], note:"项目定位是教学/学习版，未对外服务" },
  { re:"(支持|可支撑|能扛)\\s*(万|千|上万|百万)\\s*(并发|连接|用户)", ids:["D01","B01","D03"], note:"实测混合浏览流畅 16、可承载 64 并发，1024 开始超时" },
  { re:"(用|基于)\\s*(quic|webrtc|kafka|grpc)\\s*(做|实现|传输)", ids:["T01","A01","B02"], note:"控制面为 TCP，直播状态为 WebSocket，无消息队列" },
  { re:"(自动|已经|完全)\\s*(解决|修复)\\s*(了)?\\s*(续播|断点续播)", ids:["D06","X03","M05"], note:"续播是验收单中唯一未通过项，尚未闭环" },
  { re:"(服务|程序|服务器)\\s*(是|为)?\\s*(纯)?\\s*(java|golang|go语言|\\.net|node\\.js)", ids:["B02","B01"], note:"两端都是 C++/Qt" },
  { re:"(视频|媒体|文件)\\s*(上传|下载|传输)\\s*(直接)?\\s*(走|经由|通过)\\s*(业务|应用)?\\s*服务(端|器)?\\s*(进程)?", ids:["A01","B01","M02"], note:"媒体分发走 nginx 静态文件，业务进程不参与文件传输" }
];

/* ---------- 每题的扣分项 / 加分项 ---------- */
const OVERRIDES = {
  "T01":{ deduct:["不是性能问题","性能不是主因","主因不是性能"], bonus:["控制面","数据面","不是用http","qt没有内置http","base64膨胀","防内存炸弹"] },
  "T05":{ deduct:["sha256直接存","只做一次哈希","不需要pbkdf2","不用加盐"], bonus:["密码等价物","抓包","等于密码","仍需tls","质询","pake","迭代次数等于改协议","平滑升级","算法版本"] },
  "T07":{ deduct:["每条语句都是事务","天然保证一致性","不会半途而废","完全不用考虑事务"], bonus:["自动重连","隐式提交","rollback失效","结果未知","跨资源一致性","补偿逻辑","状态机","补偿"] },
  "M05":{ deduct:["视频主时钟","音频等视频","同步好才播放","丢了视频帧"], bonus:["只等不丢","解码时刻","略微领先","持续落后","best_effort_timestamp","b帧"] },
  "M03":{ deduct:["默认使用rtmps","公网可访问8081","nginx直接查库"], bonus:["回环","伪造","原子占位","完整发布名","404","nginx管流量","应用管逻辑"] },
  "T08":{ deduct:["密钥写死在客户端","硬编码key","publishkey固定"], bonus:["回环","一次性","原子","并发重放","完整发布名","嵌入流名","断流重连宽限"] },
  "D01":{ deduct:["支持高并发","千级并发","万级并发","瓶颈在配置","瓶颈在参数"], bonus:["单线程","单核","97%","负扩展","fd","64","排队","瓶颈是架构性"] },
  "D02":{ deduct:["所有接口都提升了","全面提升10倍","列表也快了10倍"], bonus:["i/o等待","cpu饱和","瓶颈转移","60秒窗口","持平","轻请求"] },
  "D05":{ deduct:["加个sleep就行","延长等待时间","忽略不处理"], bonus:["interrupt_callback","两种stop","quit标志","跨轮次","avformat_open_input","aerror_exit"] },
  "D06":{ deduct:["已经修复了续播","续播没问题","功能都正常"], bonus:["未闭环","仍未通过","分层定位","播放器内核","find_stream_info","黑屏"] },
  "A02":{ deduct:["单线程所以性能好","单线程无性能问题","瓶颈在mysql"], bonus:["无锁","排队","任何慢操作","pbkdf2","每线程连接","不能跨线程","reactor"] },
  "A03":{ deduct:["全部重写","推倒重来","完全换掉框架"], bonus:["优先级","收益","成本","不能一次全上","lvs","redis","protobuf","回滚"] },
  "X02":{ deduct:["确实是调库","没什么工作量","就是调用api"], bonus:["边界之外","半包","内存炸弹","端到端","闭环","所有权","证据"] },
  "X03":{ deduct:["没有技术债","代码质量很好","没什么问题"], bonus:["明文","2050","忙等","弃用","livehls","残留","魔法数字","环境变量","顺序","优先级"] },
  "M02":{ deduct:["可以并发上传多个文件","分片可以乱序","不需要序号校验"], bonus:["背压","幂等","序号连续","白名单","穿越","续传","原始二进制"] },
  "T04":{ deduct:["m3u8里包含视频数据","m3u8是二进制","mp4分片更好"], bonus:["endlist","自同步","0x47","pat","pmt","关键帧","idr","force_key_frames","滑动窗口","精确","精度"] },
  "T02":{ deduct:["用换行分隔即可","用json分隔","json包一层就行"], bonus:["先卡上限","内存炸弹","offset","增量","reset","半包","粘包","大端"] },
  "T06":{ deduct:["用了orm就安全","转义一下就行","拼接也没关系"], bonus:["拼结构","绑值","占位符","不能代表表名","like","%在值里"] },
  "B03":{ deduct:["没有数据库","全在内存","只用redis"], bonus:["级联","外键","索引","status","三态","chunk_done","used"] },
  "D04":{ deduct:["重推一次就好","重启服务器解决","忽略403"], bonus:["mssincelastwrite","看门狗","write失败","403原因","livehls","磁盘","权限","队列积压"] },
  "A04":{ deduct:["存在mysql里更可靠","应该持久化","重启就丢不行"], bonus:["生命周期","热路径","不可水平扩展","redis","快照恢复","幂等"] },
  "X05":{ deduct:["改完提交就行","重启一下肯定好","日志没报错就没问题"], bonus:["独立进程","真实入口","写入点","生效","已上线","可回滚","未解决","不静默"] },
  "T03":{ deduct:["解封装就是解码","容器就是编码"], bonus:["avformatcontext","avpacket","avframe","虚拟成一条流","上层的读线程","best_effort"] },
  "T09":{ deduct:["unsignedint","无符号解析","按无符号"], bonus:["signedint","补码","有符号","静音也要发","零数据","时间轴","深拷贝","悬空"] },
  "T10":{ deduct:["队列满就阻塞等待","必须保证不丢帧"], bonus:["丢最旧","保持实时","稳帧","重复上一帧","有界","3秒","看门狗","静默断网"] },
  "B04":{ deduct:["只有一条链路","就登录一条流程"], bonus:["四条","登录鉴权","上传转码","直播推流","点播播放","websocket"] },
  "M01":{ deduct:["用json包一层就行","用换行分隔"], bonus:["framedecoder","非法帧长度","断开","单线程","0x8000","requireauth"] },
  "M04":{ deduct:["读到0就是播放结束"], bonus:["假eof","delaycount","约2秒","rw_timeout","interrupt_callback","水位","seek时放行"] },
  "M06":{ deduct:["扫描放主线程","同步扫完再刷新"], bonus:["scanthread","子线程","qregistermetatype","只前进","不回退","contains","去重"] },
  "M07":{ deduct:["采集线程直接编码","都在一个线程里做"], bonus:["职责分离","不阻塞ui","directconnection","内存所有权","av_free"] },
  "A01":{ deduct:["业务进程直接发视频","媒体走tcp9000"], bonus:["控制面","数据面","解耦","独立演进","nginx","不参与文件传输","livehls"] },
  "A05":{ deduct:["转码失败自动重试","队列并发执行"], bonus:["三态","status=1","resumepending","自愈","坏文件不重试","precise","upload_task"] },
  "D03":{ deduct:["只要加redis就行","直接上kafka"], bonus:["每线程","连接隔离","pbkdf2异步","count(*)","backlog","fd","limitnofile","多进程","so_reuseport"] },
  "D07":{ deduct:["失败自动重试三次"], bonus:["权限","775","写不进","exit=0","resumepending","10分钟","坏文件不重试","4vcpu"] },
  "D08":{ deduct:["重启一下就行","不用管权限"], bonus:["775","nobody","xiaobai","enable","自启","增量","误报","config.ini","vp_port","cleanup-records","以配置为准"] },
  "B01":{ deduct:["只是调用库的demo"], bonus:["双主体","tcp","9000","nginx","hls","分片上传","控制面"] },
  "B02":{ deduct:["随便选的技术栈","没有理由"], bonus:["选型","理由","取舍","代价","零依赖","场景"] },
  "X01":{ deduct:["学了很多api","就是调用库"], bonus:["踩坑","边界","口径","诚实","不支持","架构性","以代码为准","文档冲突"] },
  "X04":{ deduct:["只写了单元测试","没有集成测试"], bonus:["tst_protocol","半包","粘包","非法长度","test_","集成","验收","20项","未通过","code-review","17处","perf-data"] },
  "X06":{ deduct:["维护两份协议","各自改各自的"], bonus:["同一份","qtcore","编不过","副本","漂移","encoderawframe","二进制","取证"] }
};

function negatedNear(text, idx, win){
  // 在命中词之前的一小段窗口内寻找否定/纠错信号，避免把"我们不用 X"误判为"我们用 X"
  const seg = text.slice(Math.max(0, idx - win), idx);
  return /(不|没|无|未|非|避免|不能|不会|不该|而不是|不是|不必|无需|不用|不需要|去掉|取消|杜绝|禁止|拒绝|排除|纠正|澄清|尚未|不应|若|如果|其实|实际上|所谓|不是用|改用|换成)/.test(seg);
}

function grade(q, answer){
  const ansRaw = String(answer || "");
  const ansNorm = norm(ansRaw);
  const len = ansNorm.length;

  const results = q.keypoints.map(function(kp, i){ return kpMatch(kp, q.id, i, ansNorm); });
  const hits = results.filter(function(r){ return r.hit; }).length;
  let totalW = 0, gotW = 0;
  q.keypoints.forEach(function(kp, i){
    const w = kp.w || 1;
    totalW += w;
    gotW += results[i].hit ? w : (results[i].ratio || 0) * w * 0.5;
  });
  const cover = Math.round(60 * (gotW / totalW));

  let comp = 0;
  if(len >= 120) comp = 8; else if(len >= 60) comp = 5; else if(len >= 25) comp = 2;
  if(len >= 25){
    let st = 0;
    for(let i=0;i<STRUCT.length;i++){
      if(ansNorm.indexOf(norm(STRUCT[i])) >= 0){ st++; if(st >= 6) break; }
    }
    comp = Math.min(14, comp + st);
  }

  const ov = OVERRIDES[q.id] || { deduct: [], bonus: [] };
  const penalties = [], bonusHits = [];
  (ov.deduct || []).forEach(function(d){
    const dn = norm(d);
    if(!dn) return;
    // 在命中的位置前找否定信号，避免"我们不需要 PBKDF2"被当成"我们不需要 PBKDF2 是错的"
    let at = ansNorm.indexOf(dn);
    while(at >= 0){
      if(!negatedNear(ansRaw, at, 40)){ penalties.push(d); break; }
      at = ansNorm.indexOf(dn, at + dn.length);
    }
  });
  (ov.bonus || []).forEach(function(d){
    const dn = norm(d);
    if(dn && ansNorm.indexOf(dn) >= 0) bonusHits.push(d);
  });
  WRONG_POOL.forEach(function(w){
    if(w.ids && w.ids.indexOf(q.id) < 0) return;
    const re = new RegExp(w.re, "i");
    let m;
    while((m = re.exec(ansRaw)) !== null){
      if(!negatedNear(ansRaw, m.index, 60)){ penalties.push(w.note); break; }
      re.lastIndex = m.index + 1;
    }
  });
  let depth = 0;
  for(let i=0;i<DEPTH.length;i++){
    if(ansNorm.indexOf(norm(DEPTH[i])) >= 0){ depth++; if(depth >= 2) break; }
  }
  const acc = Math.max(0, Math.min(20, 20 - penalties.length * 6 + Math.min(bonusHits.length + depth, 4) * 3));

  const total = Math.max(0, Math.min(100, cover + comp + acc));
  const level = total >= 85 ? "优秀" : total >= 70 ? "良好" : total >= 50 ? "合格" : "待加强";
  return { total: total, cover: cover, comp: comp, acc: acc, level: level,
           results: results, penalties: penalties, bonusHits: bonusHits, hits: hits, len: len };
}
