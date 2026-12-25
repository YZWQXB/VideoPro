-- VideoPro 服务端建库建表
-- 执行：sudo mysql < db/schema.sql
-- 表结构与 docs/protocol.md 保持一致

CREATE DATABASE IF NOT EXISTS videopro
  DEFAULT CHARSET utf8mb4 COLLATE utf8mb4_general_ci;
USE videopro;

CREATE TABLE IF NOT EXISTS user (
  id          BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
  phone       CHAR(11)     NOT NULL,
  pwd_hash    CHAR(64)     NOT NULL,          -- PBKDF2 输出 hex
  pwd_salt    CHAR(32)     NOT NULL,          -- 16 字节随机盐的 hex
  nick        VARCHAR(32)  NOT NULL DEFAULT '',
  avatar      VARCHAR(255) NOT NULL DEFAULT '',
  created_at  DATETIME     NOT NULL DEFAULT CURRENT_TIMESTAMP,
  UNIQUE KEY uk_phone (phone)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS session_token (
  token      CHAR(36) NOT NULL PRIMARY KEY,
  uid        BIGINT UNSIGNED NOT NULL,
  expire_at  DATETIME NOT NULL,
  KEY idx_uid (uid),
  CONSTRAINT fk_token_user FOREIGN KEY (uid) REFERENCES user(id) ON DELETE CASCADE
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS video (
  id         BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
  uid        BIGINT UNSIGNED NOT NULL,
  title      VARCHAR(128) NOT NULL,
  cover      VARCHAR(255) NOT NULL DEFAULT '',
  category   VARCHAR(16)  NOT NULL DEFAULT 'rec',
  description VARCHAR(512) NOT NULL DEFAULT '',
  duration   INT          NOT NULL DEFAULT 0,
  raw_path   VARCHAR(255) NOT NULL DEFAULT '',
  hls_url    VARCHAR(255) NOT NULL DEFAULT '',
  status     TINYINT      NOT NULL DEFAULT 0,   -- 0 待转码 1 可播放 2 转码失败
  views      INT          NOT NULL DEFAULT 0,
  created_at DATETIME     NOT NULL DEFAULT CURRENT_TIMESTAMP,
  KEY idx_status_created (status, created_at),
  KEY idx_status_category_created (status, category, created_at),   -- 分类列表 / 游标分页
  KEY idx_uid (uid),
  FULLTEXT KEY ft_title (title) WITH PARSER ngram,                  -- 关键字搜索（>=2 字走全文索引）
  CONSTRAINT fk_video_user FOREIGN KEY (uid) REFERENCES user(id) ON DELETE CASCADE
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS favorite (
  uid        BIGINT UNSIGNED NOT NULL,
  vid        BIGINT UNSIGNED NOT NULL,
  created_at DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP,
  PRIMARY KEY (uid, vid),
  CONSTRAINT fk_fav_user  FOREIGN KEY (uid) REFERENCES user(id)  ON DELETE CASCADE,
  CONSTRAINT fk_fav_video FOREIGN KEY (vid) REFERENCES video(id) ON DELETE CASCADE
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS watch_history (
  uid        BIGINT UNSIGNED NOT NULL,
  vid        BIGINT UNSIGNED NOT NULL,
  position   INT NOT NULL DEFAULT 0,            -- 秒
  updated_at DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP,
  PRIMARY KEY (uid, vid),
  KEY idx_uid_time (uid, updated_at),
  CONSTRAINT fk_hist_user  FOREIGN KEY (uid) REFERENCES user(id)  ON DELETE CASCADE,
  CONSTRAINT fk_hist_video FOREIGN KEY (vid) REFERENCES video(id) ON DELETE CASCADE
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS upload_task (
  upload_id   CHAR(36) PRIMARY KEY,
  uid         BIGINT UNSIGNED NOT NULL,
  file_name   VARCHAR(255) NOT NULL,
  total_size  BIGINT NOT NULL,
  chunk_size  INT    NOT NULL,
  chunk_total INT    NOT NULL,
  chunk_done  INT    NOT NULL DEFAULT 0,
  title       VARCHAR(128) NOT NULL DEFAULT '',
  category    VARCHAR(16)  NOT NULL DEFAULT 'rec',
  status      TINYINT NOT NULL DEFAULT 0,       -- 0 进行中 1 已合并 2 已取消
  created_at  DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP,
  KEY idx_uid (uid)
) ENGINE=InnoDB;

-- 一次性推流凭证：登录（或主动刷新）时生成，推流成功即作废
-- 目的：去掉客户端硬编码的 publishKey；流名随机 + 短期有效 + 只能使用一次
CREATE TABLE IF NOT EXISTS push_ticket (
  id          BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
  uid         BIGINT UNSIGNED NOT NULL,
  stream_name VARCHAR(64) NOT NULL,          -- 随机流名 u<uid>_<16hex>
  push_token  CHAR(32)    NOT NULL,          -- 校验用，随 RTMP URL 的 ?token= 传递
  expire_at   DATETIME    NOT NULL,
  used        TINYINT     NOT NULL DEFAULT 0, -- 0 未使用 1 已使用
  used_at     DATETIME    NULL,
  last_publish_at DATETIME NULL,             -- 最近一次推流成功时间，用于断流重连宽限期
  created_at  DATETIME    NOT NULL DEFAULT CURRENT_TIMESTAMP,
  UNIQUE KEY uk_stream (stream_name),
  KEY idx_uid (uid),
  KEY idx_expire (expire_at),
  CONSTRAINT fk_ticket_user FOREIGN KEY (uid) REFERENCES user(id) ON DELETE CASCADE
) ENGINE=InnoDB;
