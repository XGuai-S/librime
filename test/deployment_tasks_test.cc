//
// Copyright RIME Developers
// Distributed under the BSD License
//

#include <gtest/gtest.h>
#include <rime/component.h>
#include <rime/deployer.h>
#include <rime/lever/deployment_tasks.h>
#include <filesystem>
#include <atomic>
#include <chrono>
#include <future>
#include <stdexcept>
#include <fstream>
#include <system_error>
#include "rime/config/config_component.h"
#include "rime/registry.h"

namespace fs = std::filesystem;
using namespace rime;

namespace {
class OutcomeTask : public DeploymentTask {
 public:
  explicit OutcomeTask(bool result) : result_(result) {}
  bool Run(Deployer*) override { return result_; }

 private:
  bool result_;
};

class ThrowingOutcomeTask : public DeploymentTask {
 public:
  bool Run(Deployer*) override { throw 42; }
};

class CountingOutcomeTask : public DeploymentTask {
 public:
  explicit CountingOutcomeTask(std::atomic<int>* runs) : runs_(runs) {}
  bool Run(Deployer*) override {
    ++*runs_;
    return true;
  }
 private:
  std::atomic<int>* runs_;
};

class TestTaskFactory : public DeploymentTask::Component {
 public:
  explicit TestTaskFactory(function<DeploymentTask*()> create)
      : create_(std::move(create)) {}
  DeploymentTask* Create(TaskInitializer) override { return create_(); }
 private:
  function<DeploymentTask*()> create_;
};

class RegisteredTestTask {
 public:
  RegisteredTestTask(string name, function<DeploymentTask*()> create)
      : name_(std::move(name)) {
    Registry::instance().Register(name_, new TestTaskFactory(std::move(create)));
  }
  ~RegisteredTestTask() { Registry::instance().Unregister(name_); }
 private:
  string name_;
};

#ifndef RIME_NO_THREADING
struct WorkGate {
  std::promise<void> entered;
  std::promise<void> release;
  std::shared_future<void> released = release.get_future().share();
};
class BlockingOutcomeTask : public DeploymentTask {
 public:
  explicit BlockingOutcomeTask(WorkGate* gate) : gate_(gate) {}
  bool Run(Deployer*) override {
    gate_->entered.set_value();
    gate_->released.wait();
    return true;
  }
 private:
  WorkGate* gate_;
};
class ReleaseWorkGate {
 public:
  explicit ReleaseWorkGate(WorkGate* gate) : gate_(gate) {}
  ~ReleaseWorkGate() { gate_->release.set_value(); }
 private:
  WorkGate* gate_;
};
#endif
}  // namespace

class RimeDeploymentTasksTest : public ::testing::Test {
 protected:
  RimeDeploymentTasksTest() = default;

  void CleanUp() {
    std::error_code ec;
    fs::remove("installation.yaml", ec);
  }
  virtual void SetUp() { CleanUp(); }
  virtual void TearDown() { CleanUp(); }
};

TEST_F(RimeDeploymentTasksTest, StartWorkReportsCurrentRunOutcome) {
  Deployer deployer;
  deployer.ScheduleTask(an<DeploymentTask>(new OutcomeTask(true)));
  ASSERT_TRUE(deployer.StartWork());
  deployer.JoinWorkThread();
  EXPECT_TRUE(deployer.LastWorkSucceeded());

  // Starting an empty generation must clear a previous success.
  EXPECT_FALSE(deployer.StartWork());
  EXPECT_FALSE(deployer.LastWorkSucceeded());

  deployer.ScheduleTask(an<DeploymentTask>(new OutcomeTask(false)));
#ifdef RIME_NO_THREADING
  EXPECT_FALSE(deployer.StartWork());
#else
  ASSERT_TRUE(deployer.StartWork());
#endif
  deployer.JoinWorkThread();
  EXPECT_FALSE(deployer.LastWorkSucceeded());

  deployer.ScheduleTask(an<DeploymentTask>(new ThrowingOutcomeTask));
#ifdef RIME_NO_THREADING
  EXPECT_FALSE(deployer.StartWork());
#else
  ASSERT_TRUE(deployer.StartWork());
#endif
  deployer.JoinWorkThread();
  EXPECT_FALSE(deployer.LastWorkSucceeded());
}

TEST_F(RimeDeploymentTasksTest, BatchReceiptRemainsStableAcrossLaterGenerations) {
  RegisteredTestTask fail("test_batch_fail", [] { return new OutcomeTask(false); });
  RegisteredTestTask pass("test_batch_pass", [] { return new OutcomeTask(true); });
  RegisteredTestTask throws("test_batch_throw", [] { return new ThrowingOutcomeTask; });
  Deployer deployer;
  auto first = deployer.StartMaintenanceBatch({"test_batch_fail"});
  ASSERT_TRUE(first);
  deployer.JoinWorkThread();
  ASSERT_TRUE(first->completed());
  EXPECT_FALSE(first->succeeded());
  auto second = deployer.StartMaintenanceBatch({"test_batch_pass"});
  ASSERT_TRUE(second);
  deployer.JoinWorkThread();
  EXPECT_GT(second->generation, first->generation);
  EXPECT_TRUE(second->completed());
  EXPECT_TRUE(second->succeeded());
  EXPECT_TRUE(first->completed());
  EXPECT_FALSE(first->succeeded());
  auto third = deployer.StartMaintenanceBatch({"test_batch_throw"});
  ASSERT_TRUE(third);
  deployer.JoinWorkThread();
  EXPECT_TRUE(third->completed());
  EXPECT_FALSE(third->succeeded());
  EXPECT_FALSE(deployer.StartMaintenanceBatch({}));
  EXPECT_FALSE(deployer.IsWorking());
  EXPECT_TRUE(second->succeeded());
}

TEST_F(RimeDeploymentTasksTest, PartialFactoryFailuresPreserveUnrelatedPendingTasks) {
  std::atomic<int> batch_runs{0};
  RegisteredTestTask good("test_batch_created", [&] { return new CountingOutcomeTask(&batch_runs); });
  RegisteredTestTask empty("test_batch_null", [] { return nullptr; });
  RegisteredTestTask throws("test_batch_factory_throw", []() -> DeploymentTask* { throw 42; });
  Deployer deployer;
  auto unrelated = an<DeploymentTask>(new OutcomeTask(true));
  deployer.ScheduleTask(unrelated);
  for (const auto& failure : {"test_batch_missing", "test_batch_null", "test_batch_factory_throw"}) {
    EXPECT_FALSE(deployer.StartMaintenanceBatch({"test_batch_created", failure}));
    EXPECT_FALSE(deployer.StartMaintenanceBatch({"test_batch_created", "test_batch_created", failure}));
    EXPECT_TRUE(deployer.HasPendingTasks());
    EXPECT_FALSE(deployer.IsWorking());
    EXPECT_EQ(0, batch_runs.load());
  }
  EXPECT_EQ(unrelated, deployer.NextTask());
  EXPECT_FALSE(deployer.HasPendingTasks());
}

TEST_F(RimeDeploymentTasksTest, BatchDoesNotConsumeLegacyPendingQueue) {
  std::atomic<int> batch_runs{0};
  std::atomic<int> legacy_runs{0};
  RegisteredTestTask good("test_batch_isolated", [&] { return new CountingOutcomeTask(&batch_runs); });
  Deployer deployer;
  deployer.ScheduleTask(an<DeploymentTask>(new CountingOutcomeTask(&legacy_runs)));
  auto receipt = deployer.StartMaintenanceBatch({"test_batch_isolated"});
  ASSERT_TRUE(receipt);
  deployer.JoinWorkThread();
  EXPECT_TRUE(receipt->succeeded());
  EXPECT_EQ(1, batch_runs.load());
  EXPECT_EQ(0, legacy_runs.load());
  EXPECT_TRUE(deployer.HasPendingTasks());
  ASSERT_TRUE(deployer.StartWork());
  deployer.JoinWorkThread();
  EXPECT_EQ(1, legacy_runs.load());
  EXPECT_TRUE(receipt->succeeded());
}

TEST_F(RimeDeploymentTasksTest, PreparationFailureLeavesLegacyQueueUntouched) {
  RegisteredTestTask good("test_batch_prepare", [] { return new OutcomeTask(true); });
  Deployer deployer;
  auto unrelated = an<DeploymentTask>(new OutcomeTask(true));
  deployer.ScheduleTask(unrelated);
  EXPECT_FALSE(deployer.StartMaintenanceBatch({"test_batch_prepare"}, [] { return false; }));
  EXPECT_FALSE(deployer.StartMaintenanceBatch({"test_batch_prepare"}, []() -> bool { throw 42; }));
  EXPECT_EQ(unrelated, deployer.NextTask());
  EXPECT_FALSE(deployer.HasPendingTasks());
  EXPECT_FALSE(deployer.IsWorking());
}

#ifndef RIME_NO_THREADING
TEST_F(RimeDeploymentTasksTest, BusyBatchDoesNotAppendOrRunPreparation) {
  WorkGate gate;
  auto entered = gate.entered.get_future();
  std::atomic<int> rejected_runs{0};
  std::atomic<int> preparations{0};
  RegisteredTestTask blocked("test_batch_blocked", [&] { return new BlockingOutcomeTask(&gate); });
  RegisteredTestTask rejected("test_batch_rejected", [&] { return new CountingOutcomeTask(&rejected_runs); });
  Deployer deployer;
  auto unrelated = an<DeploymentTask>(new OutcomeTask(true));
  deployer.ScheduleTask(unrelated);
  {
    ReleaseWorkGate release(&gate);
    auto receipt = deployer.StartMaintenanceBatch({"test_batch_blocked"});
    ASSERT_TRUE(receipt);
    ASSERT_EQ(std::future_status::ready, entered.wait_for(std::chrono::seconds(5)));
    EXPECT_FALSE(receipt->completed());
    EXPECT_TRUE(deployer.IsMaintenanceMode());
    EXPECT_FALSE(deployer.StartMaintenanceBatch({"test_batch_rejected"}, [&] { ++preparations; return true; }));
    EXPECT_FALSE(deployer.StartWork());
    EXPECT_EQ(0, rejected_runs.load());
    EXPECT_EQ(0, preparations.load());
  }
  deployer.JoinWorkThread();
  EXPECT_EQ(unrelated, deployer.NextTask());
  EXPECT_FALSE(deployer.HasPendingTasks());
  EXPECT_EQ(0, rejected_runs.load());
}

TEST_F(RimeDeploymentTasksTest, WorkerLaunchFailureLeavesNoBatchAndCanRetry) {
  std::atomic<int> attempts{0};
  std::atomic<int> batch_runs{0};
  std::atomic<int> legacy_runs{0};
  RegisteredTestTask good("test_batch_launch", [&] { return new CountingOutcomeTask(&batch_runs); });
  Deployer deployer([&](function<void()> work) -> std::shared_future<void> {
    const int attempt = ++attempts;
    if (attempt == 1) throw std::runtime_error("injected launch failure");
    if (attempt == 2) return {};
    return std::async(std::launch::async, std::move(work)).share();
  });
  deployer.ScheduleTask(an<DeploymentTask>(new CountingOutcomeTask(&legacy_runs)));
  EXPECT_FALSE(deployer.StartMaintenanceBatch({"test_batch_launch"}));
  EXPECT_FALSE(deployer.StartMaintenanceBatch({"test_batch_launch"}));
  EXPECT_FALSE(deployer.IsWorking());
  EXPECT_TRUE(deployer.HasPendingTasks());
  EXPECT_EQ(0, batch_runs.load());
  auto receipt = deployer.StartMaintenanceBatch({"test_batch_launch"});
  ASSERT_TRUE(receipt);
  deployer.JoinWorkThread();
  EXPECT_TRUE(receipt->succeeded());
  EXPECT_EQ(1, batch_runs.load());
  EXPECT_EQ(0, legacy_runs.load());
  ASSERT_TRUE(deployer.StartWork());
  deployer.JoinWorkThread();
  EXPECT_EQ(1, legacy_runs.load());
}
#endif

TEST_F(RimeDeploymentTasksTest, InstallationUpdate) {
  Registry& r = Registry::instance();
  r.Register("installation_update", new Component<InstallationUpdate>);
  // initialization
  string sync_dir;
  {
    rime::Deployer deployer;
    deployer.distribution_code_name = "rime-test";
    deployer.distribution_name = "rime-test";
    deployer.distribution_version = "1.0.0";
    EXPECT_TRUE(
        deployer.RunTask("installation_update", rime::TaskInitializer()));
    Config config;
    EXPECT_TRUE(config.LoadFromFile(path("installation.yaml")));
    EXPECT_EQ(config["distribution_code_name"].ToString(), "rime-test");
    EXPECT_EQ(config["distribution_name"].ToString(), "rime-test");
    EXPECT_EQ(config["distribution_version"].ToString(), "1.0.0");
    EXPECT_TRUE(config.HasKey("backup_config_files"));
    EXPECT_TRUE(config.HasKey("install_time"));
    EXPECT_TRUE(config.HasKey("installation_id"));
    EXPECT_TRUE(config.HasKey("rime_version"));
    EXPECT_TRUE(config.HasKey("sync_dir"));
    sync_dir = config["sync_dir"].ToString();
    EXPECT_EQ(path(sync_dir), path(".") / "sync");
    EXPECT_FALSE(config.HasKey("update_time"));
  }
  // update
  string update_time;
  {
    rime::Deployer deployer;
    deployer.distribution_code_name = "rime-test";
    deployer.distribution_name = "rime-test";
    deployer.distribution_version = "2.0.0";
    EXPECT_TRUE(
        deployer.RunTask("installation_update", rime::TaskInitializer()));
    Config config;
    EXPECT_TRUE(config.LoadFromFile(path("installation.yaml")));
    EXPECT_EQ(config["distribution_code_name"].ToString(), "rime-test");
    EXPECT_EQ(config["distribution_name"].ToString(), "rime-test");
    EXPECT_EQ(config["distribution_version"].ToString(), "2.0.0");
    EXPECT_TRUE(config.HasKey("backup_config_files"));
    EXPECT_TRUE(config.HasKey("install_time"));
    EXPECT_TRUE(config.HasKey("installation_id"));
    EXPECT_TRUE(config.HasKey("rime_version"));
    EXPECT_TRUE(config.HasKey("sync_dir"));
    EXPECT_EQ(config["sync_dir"].ToString(), sync_dir);
    EXPECT_TRUE(config.HasKey("update_time"));
    update_time = config["update_time"].ToString();
    EXPECT_TRUE(!update_time.empty());
  }
  // no update
  {
    rime::Deployer deployer;
    deployer.distribution_code_name = "rime-test";
    deployer.distribution_name = "rime-test";
    deployer.distribution_version = "2.0.0";
    EXPECT_TRUE(
        deployer.RunTask("installation_update", rime::TaskInitializer()));
    Config config;
    EXPECT_TRUE(config.LoadFromFile(path("installation.yaml")));
    EXPECT_EQ(config["update_time"].ToString(), update_time);
    EXPECT_TRUE(config.HasKey("sync_dir"));
    EXPECT_EQ(config["sync_dir"].ToString(), sync_dir);
  }
}

TEST_F(RimeDeploymentTasksTest, InstallationUpdateRecover) {
  Registry& r = Registry::instance();
  r.Register("installation_update", new Component<InstallationUpdate>);
  // write a corrupted installation.yaml
  {
    std::ofstream fout("installation.yaml");
    fout << "|\n  abc";  // root node is a scalar
    fout.close();
    Config config;
    config.LoadFromFile(path("installation.yaml"));
    EXPECT_TRUE(config.IsValue(""));
  }
  {
    rime::Deployer deployer;
    deployer.distribution_code_name = "rime-test";
    deployer.distribution_name = "rime-test";
    deployer.distribution_version = "2.0.0";
    EXPECT_TRUE(
        deployer.RunTask("installation_update", rime::TaskInitializer()));
    Config config;
    EXPECT_TRUE(config.LoadFromFile(path("installation.yaml")));
    EXPECT_TRUE(config.LoadFromFile(path("installation.yaml")));
    EXPECT_EQ(config["distribution_code_name"].ToString(), "rime-test");
    EXPECT_EQ(config["distribution_name"].ToString(), "rime-test");
    EXPECT_EQ(config["distribution_version"].ToString(), "2.0.0");
    EXPECT_TRUE(config.HasKey("backup_config_files"));
    EXPECT_TRUE(config.HasKey("install_time"));
    EXPECT_TRUE(config.HasKey("installation_id"));
    EXPECT_TRUE(config.HasKey("rime_version"));
    EXPECT_TRUE(config.HasKey("sync_dir"));
    EXPECT_FALSE(config.HasKey("update_time"));  // as if it is newly installed
  }
}
