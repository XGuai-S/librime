//
// Copyright RIME Developers
// Distributed under the BSD License
//
// Regression tests for UserDictionary cache path.
//
#include <gtest/gtest.h>
#include <rime/common.h>
#include <rime/algo/syllabifier.h>
#include <rime/dict/dictionary.h>
#include <rime/dict/dict_compiler.h>
#include <rime/dict/level_db.h>
#include <rime/dict/prism.h>
#include <rime/dict/table.h>
#include <rime/dict/text_db.h>
#include <rime/dict/user_dictionary.h>
#include <rime/dict/user_db.h>

using namespace rime;

using TestDb = UserDbWrapper<TextDb>;

class CountingTestDb : public TestDb {
 public:
  using TestDb::TestDb;

  an<DbAccessor> Query(const string& key) override {
    if (key.empty())
      ++full_scans;
    return TestDb::Query(key);
  }

  int full_scans = 0;
};

static an<Dictionary> sys_dict;

static void BuildSysDict() {
  if (sys_dict)
    return;
  sys_dict.reset(new Dictionary("dictionary_test", {},
                                {New<Table>(path{"dictionary_test.table.bin"})},
                                New<Prism>(path{"dictionary_test.prism.bin"})));
  sys_dict->Remove();
  DictCompiler dc(sys_dict.get());
  ASSERT_TRUE(dc.Compile(path()));
  ASSERT_TRUE(sys_dict->Load());
}

static an<DictEntry> FindGraphEntry(UserDictionary* dict,
                                    const string& input,
                                    const string& text,
                                    size_t min_end_pos = 0) {
  SyllableGraph graph;
  Syllabifier syllabifier;
  if (syllabifier.BuildSyllableGraph(input, *sys_dict->prism(), &graph) <= 0)
    return nullptr;
  auto result = dict->Lookup(graph, 0, 0, 0, 0.0, min_end_pos);
  if (!result)
    return nullptr;
  for (auto& group : *result) {
    auto& iter = group.second;
    while (!iter.exhausted()) {
      auto entry = iter.Peek();
      if (entry && entry->text == text)
        return entry;
      iter.Next();
    }
  }
  return nullptr;
}

TEST(UserDictionarySharedCacheTest, SecondInstanceDoesNotRescanDb) {
#if RIME_USER_DICT_CACHE_ENABLED
  BuildSysDict();
  ASSERT_TRUE(sys_dict->loaded());
  auto db =
      New<CountingTestDb>(path{"shared_cache_test.txt"}, "shared_cache_test");
  if (db->Exists())
    ASSERT_TRUE(db->Remove());
  ASSERT_TRUE(db->Open());
  ASSERT_TRUE(db->MetaUpdate("/tick", "100"));
  {
    UserDictionary first("shared_cache_test", db);
    first.Attach(sys_dict->primary_table(), sys_dict->prism());
    ASSERT_TRUE(first.Load());
    const int scans = db->full_scans;
    EXPECT_GT(scans, 0);
    UserDictionary second("shared_cache_test", db);
    second.Attach(sys_dict->primary_table(), sys_dict->prism());
    ASSERT_TRUE(second.Load());
    EXPECT_EQ(scans, db->full_scans);
  }
  ASSERT_TRUE(db->Close());
  ASSERT_TRUE(db->Remove());
#else
  GTEST_SKIP() << "User dictionary cache is disabled";
#endif
}

TEST(UserDictionarySharedCacheTest,
     TransactionUpdatesAndRollbackAcrossInstances) {
#if RIME_USER_DICT_CACHE_ENABLED
  BuildSysDict();
  ASSERT_TRUE(sys_dict->loaded());
  auto db = New<UserDbWrapper<LevelDb>>(path{"shared_transaction_test.userdb"},
                                        "shared_transaction_test");
  if (db->Exists())
    ASSERT_TRUE(db->Remove());
  ASSERT_TRUE(db->Open());
  ASSERT_TRUE(db->MetaUpdate("/tick", "100"));
  {
    UserDictionary first("shared_transaction_test", db);
    UserDictionary second("shared_transaction_test", db);
    first.Attach(sys_dict->primary_table(), sys_dict->prism());
    second.Attach(sys_dict->primary_table(), sys_dict->prism());
    ASSERT_TRUE(first.Load());
    ASSERT_TRUE(second.Load());
    DictEntry entry;
    entry.text = "你好";
    entry.custom_code = "ni hao";

    ASSERT_TRUE(first.NewTransaction());
    ASSERT_TRUE(first.UpdateEntry(entry, 1));
    ASSERT_TRUE(second.UpdateEntry(entry, 1));
    auto updated = FindGraphEntry(&first, "nihao", entry.text);
    ASSERT_NE(nullptr, updated);
    EXPECT_EQ(2, updated->commit_count);
    EXPECT_NE(nullptr, FindGraphEntry(&first, "nihao", entry.text));
    EXPECT_NE(nullptr, FindGraphEntry(&second, "nihao", entry.text));
    ASSERT_TRUE(first.RevertRecentTransaction());
    EXPECT_EQ(nullptr, FindGraphEntry(&first, "nihao", entry.text));
    EXPECT_EQ(nullptr, FindGraphEntry(&second, "nihao", entry.text));

    ASSERT_TRUE(first.NewTransaction());
    ASSERT_TRUE(first.UpdateEntry(entry, 1));
    ASSERT_TRUE(first.CommitPendingTransaction());
    ASSERT_NE(nullptr, FindGraphEntry(&second, "nihao", entry.text));

    ASSERT_TRUE(second.NewTransaction());
    ASSERT_TRUE(second.UpdateEntry(entry, -1));
    EXPECT_EQ(nullptr, FindGraphEntry(&first, "nihao", entry.text));
    ASSERT_TRUE(second.RevertRecentTransaction());
    EXPECT_NE(nullptr, FindGraphEntry(&first, "nihao", entry.text));
    EXPECT_NE(nullptr, FindGraphEntry(&second, "nihao", entry.text));
  }
  ASSERT_TRUE(db->Close());
  ASSERT_TRUE(db->Remove());
#else
  GTEST_SKIP() << "User dictionary cache is disabled";
#endif
}

class UserDictionaryTest : public ::testing::Test {
 protected:
  static void SetUpTestSuite() { BuildSysDict(); }

  void SetUp() override {
    db = New<TestDb>(path{"user_dict_test.txt"}, "user_dict_test");
    if (db->Exists())
      db->Remove();
    ASSERT_TRUE(db->Open());
    ASSERT_TRUE(db->MetaUpdate("/tick", "100"));
    ud = std::make_unique<UserDictionary>("user_dict_test", db);
    ud->Attach(sys_dict->primary_table(), sys_dict->prism());
    ASSERT_TRUE(ud->Load());
  }

  void TearDown() override {
    ud.reset();
    db->Close();
    if (db->Exists())
      db->Remove();
  }

  // key format: code + " \t" + text  (trailing space before tab, see
  // user_db.cc)
  void AddEntry(const string& code,
                const string& text,
                int commits = 1,
                TickCount tick = 50) {
    UserDbValue v;
    v.commits = commits;
    v.dee = 0.5;
    v.tick = tick;
    ASSERT_TRUE(db->Update(code + " \t" + text, v.Pack()));
  }

  an<DictEntry> DoLookupWords(const string& input,
                              const string& expected_text,
                              bool predictive = false) {
    UserDictEntryIterator iter;
    ud->LookupWords(&iter, input, predictive, 0, nullptr);
    while (!iter.exhausted()) {
      auto e = iter.Peek();
      if (e && e->text == expected_text)
        return e;
      iter.Next();
    }
    return nullptr;
  }

  an<DictEntry> DoPredictiveLookup(const string& input,
                                   const string& expected_text) {
    SyllableGraph g;
    Syllabifier syllabifier;
    if (syllabifier.BuildSyllableGraph(input, *sys_dict->prism(), &g) <= 0)
      return nullptr;
    int depth = 1;
    auto collector = ud->Lookup(g, 0, 0, depth, 0);
    if (!collector)
      return nullptr;
    for (auto& kv : *collector) {
      auto& iter = kv.second;
      while (!iter.exhausted()) {
        auto e = iter.Peek();
        if (e && e->text == expected_text)
          return e;
        iter.Next();
      }
    }
    return nullptr;
  }

  an<TestDb> db;
  the<UserDictionary> ud;
};

TEST_F(UserDictionaryTest, RefreshCacheAcrossInstances) {
  auto other = std::make_unique<UserDictionary>("user_dict_test", db);
  other->Attach(sys_dict->primary_table(), sys_dict->prism());
  ASSERT_TRUE(other->Load());

  DictEntry entry;
  entry.text = "泥";
  entry.custom_code = "ni";
  ASSERT_TRUE(ud->UpdateEntry(entry, 1));

  SyllableGraph graph;
  Syllabifier syllabifier;
  ASSERT_GT(syllabifier.BuildSyllableGraph("ni", *sys_dict->prism(), &graph),
            0);
  auto result = other->Lookup(graph, 0);
  ASSERT_NE(nullptr, result);
  bool found = false;
  for (auto& group : *result) {
    auto& iter = group.second;
    while (!iter.exhausted()) {
      auto candidate = iter.Peek();
      if (candidate && candidate->text == "泥") {
        found = true;
        break;
      }
      iter.Next();
    }
  }
  EXPECT_TRUE(found);
}

TEST_F(UserDictionaryTest, ExactMatchFields) {
  AddEntry("ni", "你");
  ASSERT_TRUE(ud->Reload());
  auto e = DoLookupWords("ni", "你");
  ASSERT_NE(nullptr, e);
  EXPECT_EQ("你", e->text);
  EXPECT_EQ(1, e->commit_count);
}

TEST_F(UserDictionaryTest, ExactMatchMultipleEntries) {
  AddEntry("da", "大");
  AddEntry("da", "打");
  ASSERT_TRUE(ud->Reload());
  auto e1 = DoLookupWords("da", "大");
  ASSERT_NE(nullptr, e1);
  EXPECT_EQ("大", e1->text);
  auto e2 = DoLookupWords("da", "打");
  ASSERT_NE(nullptr, e2);
  EXPECT_EQ("打", e2->text);
}

TEST_F(UserDictionaryTest, UpdateEntryAfterLookup) {
  AddEntry("ni", "你", 1);
  ASSERT_TRUE(ud->Reload());
  auto e = DoLookupWords("ni", "你");
  ASSERT_NE(nullptr, e);
  EXPECT_EQ(1, e->commit_count);
  // update via UpdateEntry
  DictEntry update;
  update.text = "你";
  update.custom_code = "ni";
  update.commit_count = 1;
  ASSERT_TRUE(ud->UpdateEntry(update, 1));
  // should reflect the update via pending_
  auto e2 = DoLookupWords("ni", "你");
  ASSERT_NE(nullptr, e2);
  EXPECT_GE(e2->commit_count, 1);
}

TEST_F(UserDictionaryTest, AddNewEntryViaUpdateEntry) {
  DictEntry entry;
  entry.text = "泥";
  entry.custom_code = "ni";
  entry.commit_count = 1;
  ASSERT_TRUE(ud->UpdateEntry(entry, 1));
  auto e = DoLookupWords("ni", "泥");
  ASSERT_NE(nullptr, e);
  EXPECT_EQ("泥", e->text);
}

TEST_F(UserDictionaryTest, DeleteEntry) {
  AddEntry("shi", "是");
  ASSERT_TRUE(ud->Reload());
  auto e = DoLookupWords("shi", "是");
  ASSERT_NE(nullptr, e);
  // delete
  DictEntry del;
  del.text = "是";
  del.custom_code = "shi";
  ASSERT_TRUE(ud->UpdateEntry(del, -1));
  // should not appear after delete
  auto e2 = DoLookupWords("shi", "是");
  ASSERT_EQ(nullptr, e2);
}

TEST_F(UserDictionaryTest, DeleteThenRevive) {
  AddEntry("bu", "不");
  ASSERT_TRUE(ud->Reload());
  auto e = DoLookupWords("bu", "不");
  ASSERT_NE(nullptr, e);
  DictEntry del;
  del.text = "不";
  del.custom_code = "bu";
  ASSERT_TRUE(ud->UpdateEntry(del, -1));
  // revive
  DictEntry revive;
  revive.text = "不";
  revive.custom_code = "bu";
  ASSERT_TRUE(ud->UpdateEntry(revive, 1));
  auto e2 = DoLookupWords("bu", "不");
  ASSERT_NE(nullptr, e2);
  EXPECT_EQ("不", e2->text);
}

TEST_F(UserDictionaryTest, PredictiveLookup) {
  AddEntry("ni", "你");
  AddEntry("ni hao", "你好");
  ASSERT_TRUE(ud->Reload());
  auto e = DoPredictiveLookup("ni", "你好");
  ASSERT_NE(nullptr, e) << "predictive lookup should find '你好' via 'ni'";
  EXPECT_EQ("你好", e->text);
  EXPECT_GT(e->matching_code_size, 0);
}

// TransactionAbort is not applicable to TextDb (no transaction support).
// Tests using LevelDb-backed user dicts should cover this.

TEST_F(UserDictionaryTest, BatchAddThenLookup) {
  const int kCount = 50;
  for (int i = 0; i < kCount; ++i) {
    DictEntry e;
    e.text = "test" + std::to_string(i);
    e.custom_code = "ni";
    e.commit_count = 1;
    ASSERT_TRUE(ud->UpdateEntry(e, 1));
  }
  UserDictEntryIterator iter;
  ud->LookupWords(&iter, "ni", true, 0, nullptr);
  ASSERT_GT(iter.cache_size(), 0);
}

TEST_F(UserDictionaryTest, MultipleCodeSyllables) {
  AddEntry("ni hao", "你好");
  ASSERT_TRUE(ud->Reload());
  auto e = DoLookupWords("ni hao", "你好");
  ASSERT_NE(nullptr, e);
  EXPECT_EQ("你好", e->text);
}

// Simulate frontend delete-then-recommit: user forgets a phrase, then
// re-inputs and selects it again. The entry should be revived.
TEST_F(UserDictionaryTest, DeleteThenRecommitRevivesEntry) {
  // 1. User selects "你好" → entry created with commits=1
  DictEntry entry;
  entry.text = "你好";
  entry.custom_code = "ni hao";
  ASSERT_TRUE(ud->UpdateEntry(entry, 1));
  auto e1 = DoLookupWords("ni hao", "你好");
  ASSERT_NE(nullptr, e1);
  EXPECT_EQ(1, e1->commit_count);

  // 2. User deletes candidate → entry soft-deleted (commits=-1)
  DictEntry del;
  del.text = "你好";
  del.custom_code = "ni hao";
  ASSERT_TRUE(ud->UpdateEntry(del, -1));
  auto e2 = DoLookupWords("ni hao", "你好");
  ASSERT_EQ(nullptr, e2) << "deleted entry should not appear";

  // 3. User re-inputs and selects "你好" again → entry revived
  DictEntry recommit;
  recommit.text = "你好";
  recommit.custom_code = "ni hao";
  ASSERT_TRUE(ud->UpdateEntry(recommit, 1));
  auto e3 = DoLookupWords("ni hao", "你好");
  ASSERT_NE(nullptr, e3) << "revived entry should reappear";
  EXPECT_EQ("你好", e3->text);
  EXPECT_GE(e3->commit_count, 1);
}

TEST_F(UserDictionaryTest, DeleteFromAnotherInstanceInvalidatesCache) {
  auto other = std::make_unique<UserDictionary>("user_dict_test", db);
  other->Attach(sys_dict->primary_table(), sys_dict->prism());
  ASSERT_TRUE(other->Load());

  DictEntry entry;
  entry.text = "你好";
  entry.custom_code = "ni hao";
  ASSERT_TRUE(ud->UpdateEntry(entry, 1));
  ASSERT_NE(nullptr, DoLookupWords("ni hao", "你好"));

  DictEntry del;
  del.text = "你好";
  del.custom_code = "ni hao";
  ASSERT_TRUE(other->UpdateEntry(del, -1));

  UserDictEntryIterator iter;
  ud->LookupWords(&iter, "ni hao", false, 0, nullptr);
  while (!iter.exhausted()) {
    auto candidate = iter.Peek();
    ASSERT_NE(nullptr, candidate);
    EXPECT_NE("你好", candidate->text);
    iter.Next();
  }

  ASSERT_TRUE(ud->UpdateEntry(entry, 1));
  ASSERT_NE(nullptr, DoLookupWords("ni hao", "你好"));
}

TEST_F(UserDictionaryTest, GraphUpdatesAreVisibleWithIncrementalLowerBound) {
  DictEntry entry;
  entry.text = "你好";
  entry.custom_code = "ni hao";
  ASSERT_TRUE(ud->UpdateEntry(entry, 1));
  auto found = FindGraphEntry(ud.get(), "nihao", entry.text, 5);
  ASSERT_NE(nullptr, found);
  EXPECT_EQ(1, found->commit_count);
  EXPECT_DOUBLE_EQ(5.0, found->quality_len);
  EXPECT_EQ(nullptr, FindGraphEntry(ud.get(), "nihao", entry.text, 6));

  ASSERT_TRUE(ud->UpdateEntry(entry, 1));
  found = FindGraphEntry(ud.get(), "nihao", entry.text);
  ASSERT_NE(nullptr, found);
  EXPECT_EQ(2, found->commit_count);
  const double previous_weight = found->weight;
  ASSERT_TRUE(ud->UpdateEntry(entry, 0));
  found = FindGraphEntry(ud.get(), "nihao", entry.text, 5);
  ASSERT_NE(nullptr, found);
  EXPECT_EQ(2, found->commit_count);
  EXPECT_NE(previous_weight, found->weight);

  ASSERT_TRUE(ud->UpdateEntry(entry, -1));
  EXPECT_EQ(nullptr, FindGraphEntry(ud.get(), "nihao", entry.text));
  EXPECT_EQ(nullptr, FindGraphEntry(ud.get(), "nihao", entry.text, 5));
  ASSERT_TRUE(ud->UpdateEntry(entry, 1));
  EXPECT_NE(nullptr, FindGraphEntry(ud.get(), "nihao", entry.text, 5));
}

TEST_F(UserDictionaryTest, GraphAndPredictionKeepStableAndDiscardAgedEntries) {
  UserDbValue stable;
  ASSERT_TRUE(db->Update("ni hao \tstable", stable.Pack()));
  UserDbValue aged;
  aged.tick = 1;
  aged.dee = 1e-201;
  ASSERT_TRUE(db->Update("ni hao \taged", aged.Pack()));
  ASSERT_TRUE(ud->Reload());
  EXPECT_NE(nullptr, FindGraphEntry(ud.get(), "nihao", "stable"));
  EXPECT_EQ(nullptr, FindGraphEntry(ud.get(), "nihao", "aged"));
  EXPECT_NE(nullptr, DoPredictiveLookup("ni", "stable"));
  EXPECT_EQ(nullptr, DoPredictiveLookup("ni", "aged"));
}

TEST_F(UserDictionaryTest, UpdateEntryRoundTrip) {
  AddEntry("ren", "人");
  ASSERT_TRUE(ud->Reload());
  auto e = DoLookupWords("ren", "人");
  ASSERT_NE(nullptr, e);
  DictEntry update;
  update.text = e->text;
  update.code = e->code;
  update.custom_code = "ren";
  update.commit_count = e->commit_count;
  ASSERT_TRUE(ud->UpdateEntry(update, 1));
}

// Additional cache regression cases; appended to user_dictionary_test.cc only after the baseline build.
TEST_F(UserDictionaryTest, GraphLookupReflectsAddDeleteAndRevive) {
  DictEntry entry;
  entry.text = "你好";
  entry.custom_code = "ni hao ";
  ASSERT_TRUE(ud->UpdateEntry(entry, 1));
  ASSERT_NE(nullptr, FindGraphEntry(ud.get(), "nihao", entry.text));
  ASSERT_TRUE(ud->UpdateEntry(entry, -1));
  EXPECT_EQ(nullptr, FindGraphEntry(ud.get(), "nihao", entry.text));
  ASSERT_TRUE(ud->UpdateEntry(entry, 1));
  EXPECT_NE(nullptr, FindGraphEntry(ud.get(), "nihao", entry.text));
}

TEST_F(UserDictionaryTest, CachedDeletionAndDeeOnlyUpdateAreVisible) {
  AddEntry("ni", "你");
  ASSERT_TRUE(ud->Reload());
  auto before = FindGraphEntry(ud.get(), "ni", "你");
  ASSERT_NE(nullptr, before);
  DictEntry entry;
  entry.text = "你";
  entry.custom_code = "ni ";
  ASSERT_TRUE(ud->UpdateEntry(entry, 0));
  auto after = FindGraphEntry(ud.get(), "ni", "你");
  ASSERT_NE(nullptr, after);
  EXPECT_NE(before->weight, after->weight);
  ASSERT_TRUE(ud->UpdateEntry(entry, -1));
  EXPECT_EQ(nullptr, FindGraphEntry(ud.get(), "ni", "你"));
}

TEST_F(UserDictionaryTest, CachedGraphRespectsIncrementalEndBound) {
  AddEntry("ni", "你");
  AddEntry("ni hao", "你好");
  ASSERT_TRUE(ud->Reload());
  SyllableGraph graph;
  Syllabifier syllabifier;
  ASSERT_GT(syllabifier.BuildSyllableGraph("nihao", *sys_dict->prism(), &graph), 0);
  auto result = ud->Lookup(graph, 0, 0, 0, 0.0, 3);
  ASSERT_NE(nullptr, result);
  EXPECT_EQ(result->end(), result->find(2));
  EXPECT_NE(result->end(), result->find(5));
}

TEST_F(UserDictionaryTest, CachedGraphDiscardsDecayedHistoryButKeepsUntickedRows) {
  UserDbValue aged;
  aged.commits = 1;
  aged.dee = 1e-250;
  aged.tick = 1;
  ASSERT_TRUE(db->Update("ni \told", aged.Pack()));
  UserDbValue stable;
  ASSERT_TRUE(db->Update("ni \tstable", stable.Pack()));
  ASSERT_TRUE(ud->Reload());
  EXPECT_EQ(nullptr, FindGraphEntry(ud.get(), "ni", "old"));
  EXPECT_NE(nullptr, FindGraphEntry(ud.get(), "ni", "stable"));
}

TEST(UserDictionarySharedCacheTest, WarmGraphQueriesDoNotCreateDbCursors) {
  BuildSysDict();
  auto db = New<CountingTestDb>(path{"cursor_cache_test.txt"}, "cursor_cache_test");
  if (db->Exists()) ASSERT_TRUE(db->Remove());
  ASSERT_TRUE(db->Open());
  ASSERT_TRUE(db->MetaUpdate("/tick", "100"));
  UserDbValue value;
  value.commits = 2;
  value.dee = 0.5;
  value.tick = 50;
  ASSERT_TRUE(db->Update("ni \t你", value.Pack()));
  {
    UserDictionary dict("cursor_cache_test", db);
    dict.Attach(sys_dict->primary_table(), sys_dict->prism());
    ASSERT_TRUE(dict.Load());
    int before = db->full_scans;
    for (int i = 0; i < 20; ++i)
      ASSERT_NE(nullptr, FindGraphEntry(&dict, "ni", "你"));
    EXPECT_EQ(before, db->full_scans);
  }
  ASSERT_TRUE(db->Close());
  ASSERT_TRUE(db->Remove());
}

TEST_F(UserDictionaryTest, PredictivePendingKeepsDistinctCodesForSameText) {
  AddEntry("ni hao", "same");
  ASSERT_TRUE(ud->Reload());
  DictEntry entry;
  entry.text = "same";
  entry.custom_code = "ni ma ";
  ASSERT_TRUE(ud->UpdateEntry(entry, 1));
  SyllableGraph graph;
  Syllabifier syllabifier;
  ASSERT_GT(syllabifier.BuildSyllableGraph("ni", *sys_dict->prism(), &graph), 0);
  auto result = ud->Lookup(graph, 0, 0, 1);
  ASSERT_NE(nullptr, result);
  int count = 0;
  for (auto& group : *result) {
    auto& iter = group.second;
    while (!iter.exhausted()) {
      if (iter.Peek()->text == "same") ++count;
      iter.Next();
    }
  }
  EXPECT_EQ(2, count);
}

class RejectingCommitCacheDb : public UserDbWrapper<LevelDb> {
 public:
  using UserDbWrapper<LevelDb>::UserDbWrapper;
  int reject_mode = 0;
  bool CommitTransaction() override {
    if (reject_mode == 1) return false;
    if (reject_mode == 2) {
      AbortTransaction();
      return false;
    }
    return UserDbWrapper<LevelDb>::CommitTransaction();
  }
};

TEST(UserDictionarySharedCacheTest, FailedCommitDoesNotPublishOrDiscardPendingData) {
  BuildSysDict();
  auto db = New<RejectingCommitCacheDb>(path{"failed_commit_cache.userdb"}, "failed_commit_cache");
  if (db->Exists()) { ASSERT_TRUE(db->Remove()); }
  ASSERT_TRUE(db->Open());
  ASSERT_TRUE(db->MetaUpdate("/tick", "100"));
  {
    UserDictionary first("failed_commit_cache", db);
    UserDictionary second("failed_commit_cache", db);
    first.Attach(sys_dict->primary_table(), sys_dict->prism());
    second.Attach(sys_dict->primary_table(), sys_dict->prism());
    ASSERT_TRUE(first.Load());
    ASSERT_TRUE(second.Load());
    DictEntry entry;
    entry.text = "你好";
    entry.custom_code = "ni hao ";
    ASSERT_TRUE(first.NewTransaction());
    ASSERT_TRUE(first.UpdateEntry(entry, 1));
    ASSERT_NE(nullptr, FindGraphEntry(&second, "nihao", entry.text));
    db->reject_mode = 2;
    EXPECT_FALSE(first.CommitPendingTransaction());
    EXPECT_EQ(nullptr, FindGraphEntry(&first, "nihao", entry.text));
    EXPECT_EQ(nullptr, FindGraphEntry(&second, "nihao", entry.text));
    EXPECT_EQ(100u, first.tick());
    ASSERT_TRUE(first.NewTransaction());
    ASSERT_TRUE(first.UpdateEntry(entry, 1));
    db->reject_mode = 1;
    EXPECT_FALSE(first.NewTransaction());
    EXPECT_TRUE(db->in_transaction());
    EXPECT_NE(nullptr, FindGraphEntry(&second, "nihao", entry.text));
    db->reject_mode = 0;
    ASSERT_TRUE(second.CommitPendingTransaction());
    EXPECT_NE(nullptr, FindGraphEntry(&first, "nihao", entry.text));
  }
  ASSERT_TRUE(db->Close());
  ASSERT_TRUE(db->Remove());
}

class FailingCacheTestDb : public CountingTestDb {
 public:
  using CountingTestDb::CountingTestDb;
  bool fail_write = false;
  bool fail_tick = false;
  bool Update(const string& key, const string& value) override {
    return !fail_write && CountingTestDb::Update(key, value);
  }
  bool MetaUpdate(const string& key, const string& value) override {
    return !(fail_tick && key == "/tick") && CountingTestDb::MetaUpdate(key, value);
  }
};

TEST(UserDictionarySharedCacheTest, FailedWritesDoNotPublishCacheOrTick) {
  BuildSysDict();
  auto db = New<FailingCacheTestDb>(path{"failed_cache_test.txt"}, "failed_cache_test");
  if (db->Exists()) { ASSERT_TRUE(db->Remove()); }
  ASSERT_TRUE(db->Open());
  ASSERT_TRUE(db->MetaUpdate("/tick", "100"));
  {
    UserDictionary dict("failed_cache_test", db);
    dict.Attach(sys_dict->primary_table(), sys_dict->prism());
    ASSERT_TRUE(dict.Load());
    db->fail_tick = true;
    EXPECT_FALSE(dict.UpdateTickCount(1));
    EXPECT_EQ(100u, dict.tick());
    db->fail_tick = false;
    db->fail_write = true;
    DictEntry entry;
    entry.text = "泥";
    entry.custom_code = "ni ";
    EXPECT_FALSE(dict.UpdateEntry(entry, 1));
    EXPECT_EQ(100u, dict.tick());
    EXPECT_EQ(nullptr, FindGraphEntry(&dict, "ni", entry.text));
    db->fail_write = false;
    ASSERT_TRUE(dict.UpdateEntry(entry, 1));
    EXPECT_NE(nullptr, FindGraphEntry(&dict, "ni", entry.text));
  }
  ASSERT_TRUE(db->Close());
  ASSERT_TRUE(db->Remove());
}

TEST_F(UserDictionaryTest, EncodedPrefixUsesOnePendingKey) {
  DictEntry entry;
  entry.text = "你好";
  entry.custom_code = "ni hao";
  const string prefix = "\x7f" "enc\x1f";
  ASSERT_TRUE(ud->UpdateEntry(entry, 1, prefix));
  ASSERT_TRUE(ud->UpdateEntry(entry, 1, prefix));
  UserDictEntryIterator iter;
  ASSERT_EQ(1u, ud->LookupWords(&iter, prefix + "ni hao", false));
  ASSERT_NE(nullptr, iter.Peek());
  EXPECT_EQ(2, iter.Peek()->commit_count);
}

TEST_F(UserDictionaryTest, PendingPrefixKeepsEachSpellingProperties) {
  DictEntry entry;
  entry.text = "pending-exact";
  entry.custom_code = "ni ";
  ASSERT_TRUE(ud->UpdateEntry(entry, 1));
  SyllableGraph graph;
  Syllabifier syllabifier;
  ASSERT_GT(syllabifier.BuildSyllableGraph("ni", *sys_dict->prism(), &graph), 0);
  ASSERT_EQ(1u, graph.indices.at(0).size());
  auto& props = graph.indices.at(0).begin()->second;
  ASSERT_FALSE(props.empty());
  EdgeProperties alternate = *props.front();
  alternate.end_pos = 3;
  alternate.credibility -= 0.75;
  alternate.type = kFuzzySpelling;
  props.push_back(&alternate);
  graph.input_length = graph.interpreted_length = 3;
  auto result = ud->Lookup(graph, 0);
  ASSERT_NE(nullptr, result);
  ASSERT_EQ(2u, result->size());
  auto normal = result->at(2).Peek();
  auto fuzzy = result->at(3).Peek();
  ASSERT_NE(nullptr, normal);
  ASSERT_NE(nullptr, fuzzy);
  EXPECT_EQ(entry.text, normal->text);
  EXPECT_EQ(entry.text, fuzzy->text);
  EXPECT_DOUBLE_EQ(normal->weight - 0.75, fuzzy->weight);
  EXPECT_DOUBLE_EQ(2.0, normal->quality_len);
  EXPECT_DOUBLE_EQ(0.0, fuzzy->quality_len);
  result = ud->Lookup(graph, 0, 0, 0, 0.0, 3);
  ASSERT_NE(nullptr, result);
  EXPECT_EQ(result->end(), result->find(2));
  EXPECT_NE(result->end(), result->find(3));
  alternate.type = kAbbreviation;
  result = ud->Lookup(graph, 0);
  ASSERT_NE(nullptr, result);
  EXPECT_EQ(result->end(), result->find(3));
}

TEST_F(UserDictionaryTest, PendingPrefixMixPreservesPredictionAndOverrides) {
  AddEntry("ni", "exact");
  AddEntry("ni hao", "removed");
  AddEntry("ni ma", "same");
  ASSERT_TRUE(ud->Reload());
  DictEntry entry;
  entry.custom_code = "ni hao ";
  entry.text = "removed";
  ASSERT_TRUE(ud->UpdateEntry(entry, -1));
  entry.text = "same";
  ASSERT_TRUE(ud->UpdateEntry(entry, 1));
  entry.custom_code = "ni ma ";
  ASSERT_TRUE(ud->UpdateEntry(entry, 1));
  entry.custom_code = "hao ni ";
  entry.text = "unrelated";
  ASSERT_TRUE(ud->UpdateEntry(entry, 1));
  SyllableGraph graph;
  Syllabifier syllabifier;
  ASSERT_GT(syllabifier.BuildSyllableGraph("ni", *sys_dict->prism(), &graph), 0);
  auto result = ud->Lookup(graph, 0, 0, 1);
  ASSERT_NE(nullptr, result);
  auto& iter = result->at(2);
  ASSERT_NE(nullptr, iter.Peek());
  EXPECT_EQ("exact", iter.Peek()->text);
  EXPECT_TRUE(iter.Peek()->IsExactMatch());
  set<Code> codes;
  int same_count = 0;
  while (!iter.exhausted()) {
    auto e = iter.Peek();
    EXPECT_NE("removed", e->text);
    EXPECT_NE("unrelated", e->text);
    if (e->text == "same") {
      ++same_count;
      codes.insert(e->code);
      EXPECT_EQ(1u, e->matching_code_size);
    }
    iter.Next();
  }
  EXPECT_EQ(2, same_count);
  EXPECT_EQ(2u, codes.size());
  EXPECT_NE(nullptr, FindGraphEntry(ud.get(), "nihao", "same", 5));
  EXPECT_EQ(nullptr, FindGraphEntry(ud.get(), "nihao", "removed", 5));
}

TEST(UserDictionarySharedCacheTest, RepeatedLearningDoesNotRebuildWholeCache) {
  BuildSysDict();
  auto db = New<CountingTestDb>(path{"learning_cache_test.txt"}, "learning_cache_test");
  if (db->Exists()) { ASSERT_TRUE(db->Remove()); }
  ASSERT_TRUE(db->Open());
  ASSERT_TRUE(db->MetaUpdate("/tick", "100"));
  {
    UserDictionary dict("learning_cache_test", db);
    dict.Attach(sys_dict->primary_table(), sys_dict->prism());
    ASSERT_TRUE(dict.Load());
    const int scans = db->full_scans;
    DictEntry entry;
    entry.text = "你";
    entry.custom_code = "ni ";
    for (int i = 0; i < 200; ++i) {
      ASSERT_TRUE(dict.UpdateEntry(entry, 1));
      ASSERT_NE(nullptr, FindGraphEntry(&dict, "ni", entry.text));
    }
    auto found = FindGraphEntry(&dict, "ni", entry.text);
    ASSERT_NE(nullptr, found);
    EXPECT_EQ(200, found->commit_count);
    EXPECT_EQ(scans, db->full_scans);
  }
  ASSERT_TRUE(db->Close());
  ASSERT_TRUE(db->Remove());
}

class ReloadTestAccessor : public DbAccessor {
 public:
  explicit ReloadTestAccessor(vector<std::pair<string, string>> records)
      : records_(std::move(records)) {}

  bool Reset() override {
    index_ = 0;
    return !exhausted();
  }
  bool Jump(const string& key) override {
    index_ = 0;
    while (!exhausted() && records_[index_].first < key)
      ++index_;
    return !exhausted();
  }
  bool GetNextRecord(string* key, string* value) override {
    if (exhausted())
      return false;
    *key = records_[index_].first;
    *value = records_[index_++].second;
    return true;
  }
  bool exhausted() override { return index_ == records_.size(); }

 private:
  vector<std::pair<string, string>> records_;
  size_t index_ = 0;
};

class ReloadTestDb : public CountingTestDb {
 public:
  using CountingTestDb::CountingTestDb;
  ~ReloadTestDb() override { Close(); }

  bool Open() override { return loaded_ = true; }
  bool Close() override {
    loaded_ = false;
    return true;
  }
  an<DbAccessor> Query(const string& key) override {
    if (key.empty() && failed_scans > 0) {
      ++full_scans;
      --failed_scans;
      return nullptr;
    }
    if (key.empty() && !scan_keys.empty()) {
      ++full_scans;
      vector<std::pair<string, string>> records;
      for (const auto& scan_key : scan_keys)
        records.emplace_back(scan_key, data_.at(scan_key));
      return New<ReloadTestAccessor>(std::move(records));
    }
    return CountingTestDb::Query(key);
  }

  vector<string> scan_keys;
  int failed_scans = 0;
};

class UserDictionaryReloadTest : public ::testing::Test {
 protected:
  static void SetUpTestSuite() { BuildSysDict(); }

  void SetUp() override {
    db = New<ReloadTestDb>(path{"unused_reload_test.txt"}, "reload_test");
    ASSERT_TRUE(db->Open());
    ASSERT_TRUE(db->MetaUpdate("/tick", "100"));
    dict = std::make_unique<UserDictionary>("reload_test", db);
    dict->Attach(sys_dict->primary_table(), sys_dict->prism());
    ASSERT_TRUE(dict->Load());
  }

  void AddEntry(const string& code, const string& text, int commits = 1) {
    UserDbValue value;
    value.commits = commits;
    value.dee = 0.5;
    value.tick = 50;
    ASSERT_TRUE(db->Update(code + " \t" + text, value.Pack()));
  }

  an<ReloadTestDb> db;
  the<UserDictionary> dict;
};

TEST_F(UserDictionaryReloadTest, SameTickExternalUpdateAndEraseAreVisible) {
  AddEntry("ni", "updated");
  ASSERT_TRUE(dict->Reload());
  auto entry = FindGraphEntry(dict.get(), "ni", "updated");
  ASSERT_NE(nullptr, entry);
  ASSERT_EQ(1, entry->commit_count);

  AddEntry("ni", "updated", 7);
  AddEntry("ni hao", "added");
  ASSERT_TRUE(dict->Reload());
  EXPECT_EQ(100u, dict->tick());
  entry = FindGraphEntry(dict.get(), "ni", "updated");
  ASSERT_NE(nullptr, entry);
  EXPECT_EQ(7, entry->commit_count);
  EXPECT_NE(nullptr, FindGraphEntry(dict.get(), "nihao", "added"));

  ASSERT_TRUE(db->Erase("ni \tupdated"));
  ASSERT_TRUE(dict->Reload());
  EXPECT_EQ(100u, dict->tick());
  EXPECT_EQ(nullptr, FindGraphEntry(dict.get(), "ni", "updated"));
  EXPECT_NE(nullptr, FindGraphEntry(dict.get(), "nihao", "added"));
}

TEST_F(UserDictionaryReloadTest, AccessorOrderIsCheckedByParsedCodeAndText) {
#if RIME_USER_DICT_CACHE_ENABLED
  AddEntry("ni", "exact-a");
  AddEntry("ni", "exact-z");
  AddEntry("ni hao", "long-a");
  AddEntry("ni hao", "long-z");
  const string control_code = "ni \x01";
  AddEntry(control_code, "control");
  const string control_key = control_code + " \tcontrol";
  ASSERT_LT(control_key, "ni \texact-a");
  ASSERT_GT(control_code + " ", "ni ");
  const vector<vector<string>> orders = {
      {},  // Raw key order differs from parsed code order at the control byte.
      {"ni hao \tlong-z", "ni hao \tlong-a", control_key,
       "ni \texact-z", "ni \texact-a"},
      {"ni \texact-z", "ni \texact-a", control_key,
       "ni hao \tlong-z", "ni hao \tlong-a"}};
  for (size_t i = 0; i < orders.size(); ++i) {
    SCOPED_TRACE(i);
    db->scan_keys = orders[i];
    ASSERT_TRUE(dict->Reload());
    SyllableGraph graph;
    Syllabifier syllabifier;
    ASSERT_GT(syllabifier.BuildSyllableGraph("nihao", *sys_dict->prism(), &graph),
              0);
    auto result = dict->Lookup(graph, 0);
    ASSERT_NE(nullptr, result);
    for (const auto& group : vector<std::pair<size_t, vector<string>>>{
             {2, {"exact-a", "exact-z"}}, {5, {"long-a", "long-z"}}}) {
      auto found = result->find(group.first);
      ASSERT_NE(result->end(), found);
      vector<string> texts;
      auto& iter = found->second;
      while (!iter.exhausted()) {
        ASSERT_NE(nullptr, iter.Peek());
        texts.push_back(iter.Peek()->text);
        iter.Next();
      }
      EXPECT_EQ(group.second, texts);
    }
  }
#else
  GTEST_SKIP() << "User dictionary cache is disabled";
#endif
}

TEST_F(UserDictionaryReloadTest, FailedRebuildFallsBackAndRecovers) {
#if RIME_USER_DICT_CACHE_ENABLED
  AddEntry("ni", "before");
  ASSERT_TRUE(dict->Reload());
  ASSERT_NE(nullptr, FindGraphEntry(dict.get(), "ni", "before"));
  ASSERT_TRUE(db->Erase("ni \tbefore"));
  AddEntry("ni", "after");
  db->failed_scans = 2;
  EXPECT_FALSE(dict->Reload());
  EXPECT_NE(nullptr, FindGraphEntry(dict.get(), "ni", "after"));
  EXPECT_EQ(0, db->failed_scans);
  ASSERT_TRUE(dict->Reload());
  EXPECT_EQ(nullptr, FindGraphEntry(dict.get(), "ni", "before"));
  EXPECT_NE(nullptr, FindGraphEntry(dict.get(), "ni", "after"));
  const int scans = db->full_scans;
  EXPECT_NE(nullptr, FindGraphEntry(dict.get(), "ni", "after"));
  EXPECT_EQ(scans, db->full_scans);
#else
  GTEST_SKIP() << "User dictionary cache is disabled";
#endif
}

TEST(UserDictionarySharedCacheTest, ReloadDuringTransactionDoesNotLeakAfterAbort) {
#if RIME_USER_DICT_CACHE_ENABLED
  BuildSysDict();
  auto db = New<UserDbWrapper<LevelDb>>(path{"reload_abort_test.userdb"},
                                       "reload_abort_test");
  if (db->Exists())
    ASSERT_TRUE(db->Remove());
  ASSERT_TRUE(db->Open());
  ASSERT_TRUE(db->MetaUpdate("/tick", "100"));
  UserDbValue value;
  value.commits = 3;
  value.dee = 0.5;
  value.tick = 50;
  ASSERT_TRUE(db->Update("ni \tbaseline", value.Pack()));
  {
    UserDictionary first("reload_abort_test", db);
    UserDictionary second("reload_abort_test", db);
    first.Attach(sys_dict->primary_table(), sys_dict->prism());
    second.Attach(sys_dict->primary_table(), sys_dict->prism());
    ASSERT_TRUE(first.Load());
    ASSERT_TRUE(second.Load());
    ASSERT_TRUE(first.NewTransaction());
    DictEntry entry;
    entry.custom_code = "ni ";
    entry.text = "baseline";
    ASSERT_TRUE(first.UpdateEntry(entry, -1));
    entry.text = "pending";
    ASSERT_TRUE(first.UpdateEntry(entry, 1));
    ASSERT_TRUE(second.Reload());
    EXPECT_TRUE(db->in_transaction());
    EXPECT_EQ(nullptr, FindGraphEntry(&first, "ni", "baseline"));
    EXPECT_NE(nullptr, FindGraphEntry(&second, "ni", "pending"));
    ASSERT_TRUE(first.RevertRecentTransaction());
    EXPECT_FALSE(db->in_transaction());
    EXPECT_EQ(100u, first.tick());
    EXPECT_EQ(100u, second.tick());
    for (auto* dict : {&first, &second}) {
      EXPECT_EQ(nullptr, FindGraphEntry(dict, "ni", "pending"));
      auto baseline = FindGraphEntry(dict, "ni", "baseline");
      ASSERT_NE(nullptr, baseline);
      EXPECT_EQ(3, baseline->commit_count);
      ASSERT_TRUE(dict->Reload());
      EXPECT_EQ(nullptr, FindGraphEntry(dict, "ni", "pending"));
    }
  }
  ASSERT_TRUE(db->Close());
  ASSERT_TRUE(db->Remove());
#else
  GTEST_SKIP() << "User dictionary cache is disabled";
#endif
}
