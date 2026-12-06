//
// Copyright RIME Developers
// Distributed under the BSD License
//
// 2011-12-01 GONG Chen <chen.sst@gmail.com>
//
#ifndef RIME_DEPLOYER_H_
#define RIME_DEPLOYER_H_

#include <future>
#include <mutex>
#include <queue>
#include <any>
#include <atomic>
#include <cstdint>
#include <rime/common.h>
#include <rime/component.h>
#include <rime/messenger.h>

namespace rime {

class Deployer;

using TaskInitializer = std::any;

class DeploymentTask : public Class<DeploymentTask, TaskInitializer> {
 public:
  DeploymentTask() = default;
  virtual ~DeploymentTask() = default;

  virtual bool Run(Deployer* deployer) = 0;
};

class Deployer : public Messenger {
 public:
  // read-only access after library initialization {
  path shared_data_dir;
  path user_data_dir;
  path prebuilt_data_dir;
  path staging_dir;
  path sync_dir;
  string user_id;
  string distribution_name;
  string distribution_code_name;
  string distribution_version;
  string app_name;
  bool backup_config_files;
  // }

  struct WorkReceipt {
    explicit WorkReceipt(uint64_t id) : generation(id) {}
    const uint64_t generation;
    bool completed() const { return outcome_.load() != 0; }
    bool succeeded() const { return outcome_.load() == 2; }

   private:
    friend class Deployer;
    std::atomic<int> outcome_{0};  // pending, failure, success
  };
  using WorkLauncher = function<std::shared_future<void>(function<void()>)>;

  RIME_DLL Deployer();
  RIME_DLL explicit Deployer(WorkLauncher launcher);
  RIME_DLL ~Deployer();

  RIME_DLL bool RunTask(const string& task_name,
                        TaskInitializer arg = TaskInitializer());
  bool ScheduleTask(const string& task_name,
                    TaskInitializer arg = TaskInitializer());
  void ScheduleTask(an<DeploymentTask> task);
  an<DeploymentTask> NextTask();
  bool HasPendingTasks();
  void ClearPendingTasks();

  bool Run();
  bool StartWork(bool maintenance_mode = false);
  bool StartMaintenance();
  // Prepare locally; publish only this batch, with its immutable generation.
  an<const WorkReceipt> StartMaintenanceBatch(const vector<string>& task_names,
                                              function<bool()> prepare = {});
  bool IsWorking();
  bool IsMaintenanceMode();
  bool LastWorkSucceeded() const { return last_work_succeeded_.load(); }
  // the following two methods equally wait until all threads are joined
  void JoinWorkThread();
  void JoinMaintenanceThread();

  path user_data_sync_dir() const;

 private:
  using TaskQueue = std::queue<of<DeploymentTask>>;
  an<const WorkReceipt> StartPreparedWork(an<TaskQueue> batch,
                                        bool maintenance_mode,
                                        const function<bool()>& prepare = {});
  bool RunTasks(TaskQueue* batch);
  void ExecuteWork(an<WorkReceipt> receipt, an<TaskQueue> batch);

  TaskQueue pending_tasks_;
  mutable std::mutex mutex_;
  std::shared_future<void> work_;
  WorkLauncher launcher_;
  uint64_t work_generation_ = 0;
  bool working_ = false;
  std::atomic<bool> last_work_succeeded_{false};
  bool maintenance_mode_ = false;
};

RIME_DLL an<const Deployer::WorkReceipt> StartMaintenanceWithReceipt(bool full_check);
RIME_DLL an<const Deployer::WorkReceipt> StartUserDataSyncWithReceipt();

}  // namespace rime

#endif  // RIME_DEPLOYER_H_
