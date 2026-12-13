#pragma once

namespace divisi::journal_detail {

inline constexpr int kApplicationId = 0x44495649; // "DIVI"
inline constexpr int kDatabaseVersion = 1;

inline constexpr char kCreateSchemaSql[] =
    "BEGIN EXCLUSIVE;"
    "CREATE TABLE repository_meta(key TEXT PRIMARY KEY, value TEXT NOT NULL);"
    "CREATE TABLE objects(hash TEXT PRIMARY KEY CHECK(length(hash)=64), size_bytes INTEGER NOT NULL CHECK(size_bytes>=0));"
    "CREATE TABLE assets(hash TEXT PRIMARY KEY CHECK(length(hash)=64), size_bytes INTEGER NOT NULL CHECK(size_bytes>=0));"
    "CREATE TABLE revisions(revision_id TEXT PRIMARY KEY CHECK(length(revision_id)=64),"
    " branch TEXT NOT NULL, author TEXT NOT NULL, label TEXT NOT NULL,"
    " snapshot_hash TEXT NOT NULL REFERENCES objects(hash), created_ms INTEGER NOT NULL);"
    "CREATE TABLE revision_parents(revision_id TEXT NOT NULL REFERENCES revisions(revision_id),"
    " parent_revision_id TEXT NOT NULL REFERENCES revisions(revision_id), ordinal INTEGER NOT NULL CHECK(ordinal>=0),"
    " PRIMARY KEY(revision_id,ordinal), UNIQUE(revision_id,parent_revision_id));"
    "CREATE TABLE branches(name TEXT PRIMARY KEY, head_revision TEXT REFERENCES revisions(revision_id),"
    " author TEXT NOT NULL, created_ms INTEGER NOT NULL);"
    "CREATE TABLE revision_history_metadata("
    " revision_id TEXT PRIMARY KEY REFERENCES revisions(revision_id),"
    " history_action TEXT NOT NULL CHECK(history_action IN ('undo','redo')) ,"
    " history_target TEXT NOT NULL REFERENCES revisions(revision_id),"
    " CHECK(length(history_target)=64), CHECK(history_target<>revision_id));"
    "CREATE INDEX revisions_branch_time ON revisions(branch, created_ms DESC);"
    "PRAGMA application_id=1145656905;"
    "PRAGMA user_version=1;"
    "COMMIT;";

} // namespace divisi::journal_detail
