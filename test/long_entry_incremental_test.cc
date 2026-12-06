// Regression tests for long phrases in incremental dictionary lookups.
#include <gtest/gtest.h>
#include <rime/algo/syllabifier.h>
#include <rime/dict/dictionary.h>
#include <rime/dict/prism.h>
#include <rime/dict/table.h>
#include <rime/dict/vocabulary.h>

namespace {
using namespace rime;

class LongEntryIncrementalTest : public ::testing::Test {
 protected:
  void SetUp() override {
    table_ = New<Table>(path{"incremental_long.table.bin"});
    prism_ = New<Prism>(path{"incremental_long.prism.bin"});
    table_->Remove();
    prism_->Remove();
    Syllabary syllabary{"a", "b", "c", "d"};
    Vocabulary vocabulary;
    for (int id = 0; id != 4; ++id) {
      Code code;
      code.push_back(id);
      vocabulary[id].entries.push_back(
          {string(1, static_cast<char>('A' + id)), code, 1.0});
    }
    vocabulary[0].next_level = New<Vocabulary>();
    auto level2 = vocabulary[0].next_level;
    (*level2)[1].next_level = New<Vocabulary>();
    auto level3 = (*level2)[1].next_level;
    (*level3)[2].next_level = New<Vocabulary>();
    auto level4 = (*level3)[2].next_level;
    Code code;
    for (int id = 0; id != 4; ++id)
      code.push_back(id);
    (*level4)[-1].entries.push_back({"ABCD", code, 10.0});
    ASSERT_TRUE(table_->Build(syllabary, vocabulary, 5));
    ASSERT_TRUE(table_->Save());
    ASSERT_TRUE(prism_->Build(syllabary));
    ASSERT_TRUE(prism_->Save());
    dict_ = std::make_unique<Dictionary>("incremental_long", vector<string>{},
                                         vector<an<Table>>{table_}, prism_);
    ASSERT_TRUE(dict_->Load());

    // In "aabcd", the phrase starts at 1, its index ends at 4, and it ends at 5.
    graph_.input_length = graph_.interpreted_length = 5;
    const int ids[] = {0, 0, 1, 2, 3};
    for (size_t pos = 0; pos != 5; ++pos) {
      graph_.vertices[pos] = kNormalSpelling;
      auto& properties = graph_.edges[pos][pos + 1][ids[pos]];
      properties.type = kNormalSpelling;
      properties.end_pos = pos + 1;
      graph_.indices[pos][ids[pos]].push_back(&properties);
    }
    graph_.vertices[5] = kNormalSpelling;
  }

  an<DictEntry> FindAbcd(const an<DictEntryCollector>& collector) {
    if (!collector)
      return nullptr;
    auto found = collector->find(5);
    if (found == collector->end())
      return nullptr;
    auto iter = found->second;
    while (!iter.exhausted()) {
      auto entry = iter.Peek();
      if (entry->text == "ABCD")
        return entry;
      iter.Next();
    }
    return nullptr;
  }

  void TearDown() override {
    dict_.reset();
    if (table_)
      table_->Remove();
    if (prism_)
      prism_->Remove();
  }

  an<Table> table_;
  an<Prism> prism_;
  the<Dictionary> dict_;
  SyllableGraph graph_;
};

TEST_F(LongEntryIncrementalTest, LowerBoundUsesFullPhraseEnd) {
  auto full = FindAbcd(dict_->Lookup(graph_, 1));
  ASSERT_NE(nullptr, full);
  auto incremental = FindAbcd(dict_->Lookup(graph_, 1, nullptr, false, 0.0, 5));
  ASSERT_NE(nullptr, incremental);
  EXPECT_EQ(full->code, incremental->code);
  EXPECT_DOUBLE_EQ(full->weight, incremental->weight);
  EXPECT_DOUBLE_EQ(full->quality_len, incremental->quality_len);
  EXPECT_EQ(nullptr, FindAbcd(dict_->Lookup(graph_, 1, nullptr, false, 0.0, 6)));
}

TEST_F(LongEntryIncrementalTest, MultiStartIncludesLongPhraseOrigin) {
  const vector<size_t> starts{0, 1, 2, 3, 4};
  auto full = dict_->LookupAll(graph_, starts);
  ASSERT_TRUE(full.count(1));
  ASSERT_NE(nullptr, FindAbcd(full.at(1)));
  auto incremental = dict_->LookupAll(graph_, starts, nullptr, false, 5);
  ASSERT_TRUE(incremental.count(1));
  EXPECT_NE(nullptr, FindAbcd(incremental.at(1)));
  for (const auto& origin : incremental) {
    for (const auto& group : *origin.second)
      EXPECT_GE(group.first, 5);
  }
}

TEST_F(LongEntryIncrementalTest, ShortEntriesStillRespectLowerBound) {
  auto result = dict_->Lookup(graph_, 4, nullptr, false, 0.0, 5);
  ASSERT_NE(nullptr, result);
  ASSERT_TRUE(result->count(5));
  ASSERT_FALSE(result->at(5).exhausted());
  EXPECT_EQ("D", result->at(5).Peek()->text);
  EXPECT_EQ(nullptr, dict_->Lookup(graph_, 4, nullptr, false, 0.0, 6));
}

TEST_F(LongEntryIncrementalTest, BlacklistStillExcludesLongPhrase) {
  const hash_set<string> blacklist{"ABCD"};
  auto result = dict_->LookupAll(graph_, {1}, &blacklist, false, 5);
  if (result.count(1)) {
    EXPECT_EQ(nullptr, FindAbcd(result.at(1)));
  }
}
}  // namespace
