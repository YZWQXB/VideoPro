> **已过期**：v2 已按评审意见简化（登录不做校验、注册只留手机号/密码/确认密码、主界面缩小到 1040×680），当前实现请看 `ui-review-v2.md`。

# VideoPro 前端界面 v1（仿哔哩哔哩）评审说明

> 版本：v1（可编译、可运行、仅视图层）
> 环境：Qt 5.12.11 MinGW 32-bit / qmake / Qt Designer
> 截图目录：`screenshots/ui-v1/`
> 本文档只说明「样式怎么组织」和「交互怎么走」，不含业务实现。

---

## 1. 交付内容

| 文件 | 作用 | 规模 |
| --- | --- | --- |
| `resources/style.qss` | **全局唯一样式来源**：配色、圆角、字体、hover/focus/checked/disabled 状态 | 703 行 |
| `resources/resources.qrc` | 把 qss 打进资源，前缀 `/`，运行时路径 `:/style.qss` | 4 行 |
| `loadlogin.ui` | 登录 / 注册窗口布局（420×560） | 683 行 |
| `loadlogin.h/.cpp` | 页签切换、密码可见、验证码倒计时、表单校验与提示 | 298 行 |
| `videomenu.ui` | 主界面布局（1280×800，最小 1100×720），9 个页面 | 3193 行 |
| `videomenu.h/.cpp` | 导航切页、选中态同步、封面比例、表格列宽 | 251 行 |
| `main.cpp` | 装样式、走「登录 → 主界面」流程、调试开关 | 105 行 |
| `VideoPro.pro` | 增加 `RESOURCES += resources/resources.qrc` | 改动 1 行 |

编译（与原来一致）：

```bash
qmake VideoPro.pro -spec win32-g++ "CONFIG+=debug"
mingw32-make -f Makefile.Debug
```

原来的 `dialog.h/.cpp/.ui`（播放器）**未改动**，随时可以退回「启动直接进播放器」的旧行为。

---

## 2. 样式组织方式

### 2.1 三层分工（核心约定）

```
① style.qss        只认 objectName 与动态属性，不认具体控件层次
② .ui              只描述控件树 + 布局 + 动态属性（role / cover），不写任何 styleSheet
③ .cpp             只管交互（切页、校验、倒计时），不碰颜色和像素
```

好处：改配色只动一个文件；改布局只动 `.ui`；写逻辑不用关心长得怎样。

### 2.2 选择器策略

| 场景 | 用法 | 例子 |
| --- | --- | --- |
| 独一无二的关键控件 | `#objectName` | `QPushButton#pb_login { background:#FB7299; }` |
| 一类控件（多个页面复用） | 动态属性 `[role="..."]` | `QPushButton[role="side"]:checked { ... }` |
| 卡片 / 封面 | `QFrame[role="card"]`、`QLabel[cover="true"]` | hover 变粉色描边 |
| 一节的分组标题 | `QLabel[role="sideGroup"]` | 侧栏「发现 / 我的 / 创作」 |

动态属性在 `.ui` 里这样声明（Designer 里也能看到，但推荐直接写 XML）：

```xml
<property name="role" stdset="0">
 <string>side</string>
</property>
```

现有的 `role` 取值：`topnav` `side` `sideGroup` `cat` `card` `cTitle` `cMeta` `pageTitle` `block` `status` `third` `primary` `link` `hline`。
`cover="true"` 单独用布尔属性，方便以后换真图时统一去掉。

### 2.3 B 站色板（集中在 `style.qss` 头部注释）

| 语义 | 色值 |
| --- | --- |
| 主色（粉） | `#FB7299` |
| hover | `#FC8BAB` |
| pressed | `#E45C82` |
| 强调蓝（链接） | `#00AEEC` |
| 主文字 | `#18191C` |
| 次文字 | `#61666D` |
| 弱文字 | `#9499A0` |
| 边框 | `#E3E5E7` |
| 页面底 | `#F6F7F8` |
| 成功提示 | `#21A675` |
| 错误提示 | `#F56C6C` |

### 2.4 新增页面时怎么做

1. 在 `videomenu.ui` 的 `st_content` 里加一页，控件起名（`pb_xxx` / `lb_xxx` / `tw_xxx`）；
2. 需要复用的样式给一个 `role`，独有的直接用 objectName 在 qss 里加规则；
3. 在 `videomenu.cpp` 的 `showPage()` 标题表里加一行，在 `connectNav()` 里连一个 `onNavXxx()`；
4. 若是卡片网格，参照 `setupGrid()` 加底部弹簧，卡片就不会被拉成一整块空白。

---

## 3. 踩过的坑（后续必须遵守）

1. **`[role="..."]` 属性选择器不生效** —— Qt 在控件 `polish` 时就按当时的属性值算好样式并缓存，而 uic 是在 `setupUi()` 末尾才 `setProperty`，导致属性选择器全部失配（表现为卡片是 Windows 原生灰）。
   解决：`VideoMenu::refreshStyle()` 对 `findChildren<QWidget*>()` 逐个 `unpolish/polish`，并且**在构造函数里 `setupUi()` 之后调用一次**。
   同理，运行期改 `state` 属性（红/绿提示）后必须 `unpolish+polish`，见 `loadlogin.cpp` 里的 `repolish()`。

2. **不要覆写 `QComboBox::drop-down`** —— 一旦自己接管这个子控件，Qt 就不再画下拉箭头，看起来像只读输入框。交给 Qt 默认绘制即可。

3. **卡片网格会被竖向拉满** —— `QGridLayout` 只有一行时（直播页），行高会把卡片拉成一大块空白。解决：在最后一行下面插一个 `QSizePolicy::Expanding` 弹簧（`setupGrid()` 已做）。

4. **封面不能用固定高度** —— 用事件过滤器跟随控件自身宽度算 `16:9`，并在 `Resize` 里更新（`fitCover()`）；用 `resizeEvent` 会拿到布局中途的宽度，算出偏矮的比例。

5. **表格列宽按内容给** —— 默认几列加起来才 200 多像素，右边一大片白。统一 `QHeaderView::Stretch` + 隐藏行号 + 关网格线。

6. **高 DPI** —— `Qt::AA_EnableHighDpiScaling` 必须在 `QApplication` 构造前设置，否则 125%/150% 缩放下布局会挤。

---

## 4. 主要交互逻辑

### 4.1 登录 / 注册（`loadlogin`）

| 交互 | 实现 |
| --- | --- |
| 顶部「登录 / 注册」切换 | `pb_tabLogin` / `pb_tabRegister` 同父容器 + `autoExclusive` 互斥 → `onTabClicked(page)` 切 `st_pages`，同时清空上一次提示、把焦点放到对应第一个输入框 |
| 密码可见 | `tb_pwdEye` 切换 `QLineEdit::Normal/Password`，按钮文字在「显示 / 隐藏」间变化 |
| 获取验证码 | 先校验账号格式，通过则按钮禁用并开始 60 秒倒计时（`m_codeTimer` 1000ms + `m_countdown`），倒计时结束恢复「获取验证码」；`le_regCode` 限 6 位 |
| 登录校验 | 账号须为手机号（`^1[3-9]\d{9}$`）或邮箱；密码 8–20 位且同时含字母与数字；未勾选协议时提示而非直接灰按钮（让用户知道为什么点不动） |
| 提示反馈 | `lb_error` / `lb_regError` 一套两色：错误 `#F56C6C`、成功 `#21A675`，靠动态属性 `state` 切换 + `repolish` |
| 注册成功 | 回到登录页，并用绿色提示「注册成功，请使用新账号登录」，账号框预填注册账号 |
| 回车提交 | 账号/密码/确认密码上接 `returnPressed`，符合桌面端习惯 |
| 输入即清错 | 四个输入框 `textEdited` → `clearErrors()` |

校验通过后调用 `accept()`，由 `main.cpp` 决定进主界面；**没有任何网络请求**，账号体系留待接 TCP 后再补。

### 4.2 主界面（`VideoMenu`）

页面索引与 `QStackedWidget` 顺序严格对应：

| 索引 | 页面 | 覆盖的 XMind 功能点 |
| --- | --- | --- |
| 0 | `page_home` 首页推荐 | 1.4 首页信息流、分类筛选（推荐/动画/游戏/知识/音乐/生活）、封面卡片 |
| 1 | `page_live` 直播广场 | 1.4 直播列表、人气值、在播状态、「我要开播」入口 |
| 2 | `page_tv` 电视频道 | 1.4 频道列表（CCTV/卫视/自定义 RTMP）+ 播放区占位 |
| 3 | `page_short` 短视频 | 1.4 短视频流（标题、UP 主、点赞/评论） |
| 4 | `page_fav` 我的收藏 | 1.4 收藏（空态文案说明「登录后同步云端」） |
| 5 | `page_history` 观看历史 | 1.4 历史记录（表格：视频 / 观看进度 / 最后观看） |
| 6 | `page_library` 本地媒体库 | 1.4 本地媒体（文件名 / 时长 / 大小 / 添加时间 + 添加、扫描入口） |
| 7 | `page_upload` 上传管理 | 1.4 上传（拖拽区 + 队列表格 + 进度 + 开始/取消） |
| 8 | `page_settings` 设置 | 1.3 推流参数（RTMP 地址 / 画质 / 帧率 / 硬件编码）、1.5 业务服务器与登录态、本地缓存目录 |

| 交互 | 实现 |
| --- | --- |
| 顶栏 / 侧栏切页 | 两组按钮各自 `autoExclusive`，`showPage(n)` 统一切页 + 同步两组选中态 + 改窗口标题（`VideoPro - 首页`） |
| 侧栏分组 | 「发现」「我的」「创作」是三段 `QLabel[role="sideGroup"]`，不做交互，只做视觉分区 |
| 选中态 | 侧栏选中 = 浅粉底 + 左侧 3px 粉条 + 粉字加粗；顶栏选中 = 粉字 |
| 卡片 hover | `QFrame[role="card"]:hover` 变粉色描边（截图里第二张卡片就是这个状态） |
| 表格空态 | 空表时在 `viewport` 上压一行灰色提示，`rowsInserted/rowsRemoved` 自动隐藏/显示 |
| 底部状态栏 | 网络 / 账号 / 推流 / 版本四段，全部是占位文本，等业务接入后改 `setText` |

**没有写任何业务逻辑**：点击卡片不会打开播放器，点「开始上传」不会真上传，设置页的「测试连接」「保存设置」不落盘。这些都是有意留空，等播放器内核与业务模块接进来再补。

### 4.3 调试开关（`main.cpp`）

```bash
VideoPro.exe                          # 正常流程：登录 → 主界面
VideoPro.exe --menu                   # 跳过登录，直接进主界面
VideoPro.exe --shot out.png [page]    # 渲染指定页（0~8）成 PNG 后退出
VideoPro.exe --shot-login out.png     # 只导出登录页
VideoPro.exe --shot-register out.png  # 只导出注册页
```

截图用 `QWidget::grab()` 自渲染，不依赖屏幕抓取，窗口被遮挡也能出图，方便后续每次改样式都留一版对比图。

---

## 5. 已知限制 / 需要你拍板的点

1. **封面是渐变占位块**，没有真图。接真实封面时把 `QLabel[cover="true"]` 换成 `QPixmap`，`fitCover()` 的 16:9 逻辑可以直接复用。
2. **短视频页是整宽卡片竖排**（封面固定 200 高）。如果你要 B 站那种「左侧竖封面 + 右侧信息」的双列布局，需要改 `page_short` 的卡片内部结构，我可以下一版调。
3. **收藏 / 历史 / 媒体库三页是空态**，只有表格骨架和空表提示，没有示例数据。要不要塞几条假数据方便看排版？
4. **设置页分组标题在框内**，B 站风格一般是标题在框外上方。现在这样是 `QGroupBox` 默认行为，改的话需要换成「QLabel + QFrame」组合。
5. **窗口底 1280×800，最小 1100×720**，再窄没有做响应式（侧栏不会收起）。桌面端够用，若要支持小屏需要加断点。
6. **主题只做了浅色**，没有深色模式。
7. 登录页「自动登录 / 忘记密码 / 微信 / QQ」都是纯视图，点了只给提示，没有真实链路。

---

## 6. 截图索引（`screenshots/ui-v1/`）

| 文件 | 内容 |
| --- | --- |
| `00_login.png` | 登录页（默认态） |
| `01_register.png` | 注册页（验证码按钮、协议勾选） |
| `02_home.png` | 首页：分类筛选 + 6 张视频卡片 |
| `03_live.png` | 直播广场：3 张直播卡 + 「我要开播」 |
| `04_tv.png` | 电视频道：频道列表 + 播放区占位 |
| `05_short.png` | 短视频：2 条竖向卡片 |
| `06_fav.png` | 我的收藏：空态 |
| `07_history.png` | 观看历史：表格空态 |
| `08_library.png` | 本地媒体库：表格空态 + 右上操作 |
| `09_upload.png` | 上传管理：拖拽区 + 队列 + 开始/取消 |
| `10_settings.png` | 设置：推流 / 服务器 / 本地三组 |
