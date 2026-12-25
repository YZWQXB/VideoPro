-- 2026-12-25 Phase 2：列表复合索引 + 标题全文索引（ngram）
-- 适用：现有数据库升级（新库直接由 schema.sql 建好）。
-- 注意：MySQL 8 的 ADD INDEX 不支持 IF NOT EXISTS；重复执行会报 Duplicate key name，
--       执行前可先 SHOW INDEX FROM video 确认尚未创建。
-- 已在虚机应用（2026-12-25），ngram_token_size=2。

ALTER TABLE video
  ADD INDEX idx_status_category_created (status, category, created_at),
  ADD FULLTEXT INDEX ft_title (title) WITH PARSER ngram;
