//
// Copyright RIME Developers
// Distributed under the BSD License
//
// 2011-12-01 GONG Chen <chen.sst@gmail.com>
//
#include <chrono>
#include <exception>
#include <stdexcept>
#include <utility>
#include <rime/common.h>
#include <rime/deployer.h>
#include <rime/module.h>
#include <rime/service.h>
#include <rime/setup.h>

namespace rime {

Deployer::Deployer()
    : shared_data_dir("."),
      user_data_dir("."),
      prebuilt_data_dir("build"),
      staging_dir("build"),
      sync_dir("sync"),
      user_id("unknown"),
      backup_config_files(true),
      launcher_([](function<void()> work) {
        return std::async(std::launch::async, std::move(work)).share();
      }) {}

Deployer::Deployer(WorkLauncher launcher) : Deployer() {
  launcher_ = std::move(launcher);
}

Deployer::~Deployer() {
  JoinWorkThread();
}

bool Deployer::RunTask(const string& task_name, TaskInitializer arg) {
  auto c = DeploymentTask::Require(task_name);
  if (!c) {
    LOG(ERROR) << "unknown deployment task: " << task_name;
    return false;
  }
  the<DeploymentTask> t(c->Create(arg));
  if (!t) {
    LOG(ERROR) << "error creating deployment task: " << task_name;
    return false;
  }
  return t->Run(this);
}

bool Deployer::ScheduleTask(const string& task_name, TaskInitializer arg) {
  auto c = DeploymentTask::Require(task_name);
  if (!c) {
    LOG(ERROR) << "unknown deployment task: " << task_name;
    return false;
  }
  an<DeploymentTask> t(c->Create(arg));
  if (!t) {
    LOG(ERROR) << "error creating deployment task: " << task_name;
    return false;
  }
  ScheduleTask(t);
  return true;
}

void Deployer::ScheduleTask(an<DeploymentTask> task) {
  std::lock_guard<std::mutex> lock(mutex_);
  pending_tasks_.push(task);
}

an<DeploymentTask> Deployer::NextTask() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!pending_tasks_.empty()) {
    auto result = pending_tasks_.front();
    pending_tasks_.pop();
    return result;
  }
  // there is still chance that a task is added by another thread
  // right after this call... careful.
  return nullptr;
}

bool Deployer::HasPendingTasks() {
  std::lock_guard<std::mutex> lock(mutex_);
  return !pending_tasks_.empty();
}

void Deployer::ClearPendingTasks() {
  std::lock_guard<std::mutex> lock(mutex_);
  while (!pending_tasks_.empty()) pending_tasks_.pop();
}

bool Deployer::Run() {
  return RunTasks(nullptr);
}

bool Deployer::RunTasks(TaskQueue* batch) {
  auto next = [&]() -> an<DeploymentTask> {
    if (!batch) return NextTask();
    if (batch->empty()) return nullptr;
    auto task = batch->front();
    batch->pop();
    return task;
  };
  LOG(INFO) << "running deployment tasks:";
  message_sink_("deploy", "start");
  int success = 0;
  int failure = 0;
  do {
    while (auto task = next()) {
      try {
        if (task->Run(this))
          ++success;
        else
          ++failure;
      } catch (const std::exception& ex) {
        ++failure;
        LOG(ERROR) << "Error deploying: " << ex.what();
      }
      // boost::this_thread::interruption_point();
    }
    LOG(INFO) << success + failure << " tasks ran: " << success << " success, "
              << failure << " failure.";
    message_sink_("deploy", !failure ? "success" : "failure");
    // new tasks could have been enqueued while we were sending the message.
    // before quitting, double check if there is nothing left to do.
  } while (!batch && HasPendingTasks());
  return !failure;
}

an<const Deployer::WorkReceipt> Deployer::StartMaintenanceBatch(
    const vector<string>& task_names, function<bool()> prepare) {
  if (task_names.empty() || IsWorking()) return nullptr;
  an<TaskQueue> batch;
  try {
    batch = New<TaskQueue>();
    for (const auto& name : task_names) {
      auto component = DeploymentTask::Require(name);
      if (!component) return nullptr;
      an<DeploymentTask> task(component->Create(TaskInitializer()));
      if (!task) return nullptr;
      batch->push(std::move(task));
    }
  } catch (const std::exception& ex) {
    LOG(ERROR) << "Failed to prepare deployment batch: " << ex.what();
    return nullptr;
  } catch (...) {
    LOG(ERROR) << "Failed to prepare deployment batch.";
    return nullptr;
  }
  return StartPreparedWork(std::move(batch), true, prepare);
}

an<const Deployer::WorkReceipt> Deployer::StartPreparedWork(
    an<TaskQueue> batch, bool maintenance_mode, const function<bool()>& prepare) {
  std::shared_future<void> retired;
  an<WorkReceipt> receipt;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (working_) return nullptr;
    last_work_succeeded_.store(false);
    if ((batch && batch->empty()) || (!batch && pending_tasks_.empty()))
      return nullptr;
    try {
      // Preparation may run synchronous tasks, but must not reenter this deployer.
      if (prepare && !prepare()) return nullptr;
      receipt = New<WorkReceipt>(++work_generation_);
      retired = std::move(work_);
      maintenance_mode_ = maintenance_mode;
      working_ = true;
#ifndef RIME_NO_THREADING
      work_ = launcher_([this, receipt, batch]() mutable {
        ExecuteWork(receipt, std::move(batch));
      });
      if (!work_.valid()) throw std::runtime_error("invalid deployment worker");
      batch.reset();
#endif
    } catch (const std::exception& ex) {
      LOG(ERROR) << "Failed to start deployment worker: " << ex.what();
      working_ = false;
      if (receipt) receipt->outcome_.store(1);
      return nullptr;
    } catch (...) {
      LOG(ERROR) << "Failed to start deployment worker.";
      working_ = false;
      if (receipt) receipt->outcome_.store(1);
      return nullptr;
    }
  }
#ifdef RIME_NO_THREADING
  ExecuteWork(receipt, std::move(batch));
#endif
  return receipt;
}

void Deployer::ExecuteWork(an<WorkReceipt> receipt, an<TaskQueue> batch) {
  bool result = false;
  try {
    result = RunTasks(batch.get());
  } catch (const std::exception& ex) {
    LOG(ERROR) << "Uncaught deployment worker error: " << ex.what();
  } catch (...) {
    LOG(ERROR) << "Uncaught deployment worker error.";
  }
  batch.reset();
  std::lock_guard<std::mutex> lock(mutex_);
  receipt->outcome_.store(result ? 2 : 1);
  last_work_succeeded_.store(result);
  working_ = false;
}

bool Deployer::StartWork(bool maintenance_mode) {
  auto receipt = StartPreparedWork(nullptr, maintenance_mode);
#ifdef RIME_NO_THREADING
  return receipt && receipt->succeeded();
#else
  return receipt != nullptr;
#endif
}

bool Deployer::StartMaintenance() {
  return StartWork(true);
}

bool Deployer::IsWorking() {
  std::lock_guard<std::mutex> lock(mutex_);
  return working_;
}

bool Deployer::IsMaintenanceMode() {
  std::lock_guard<std::mutex> lock(mutex_);
  return maintenance_mode_ && working_;
}

void Deployer::JoinWorkThread() {
  std::shared_future<void> work;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    work = work_;
  }
  if (work.valid()) work.get();
}

void Deployer::JoinMaintenanceThread() {
  JoinWorkThread();
}

an<const Deployer::WorkReceipt> StartMaintenanceWithReceipt(bool full_check) {
  LoadModules(kDeployerModules);
  Deployer& deployer(Service::instance().deployer());
  return deployer.StartMaintenanceBatch(
      {"workspace_update", "user_dict_upgrade", "cleanup_trash"},
      [&] {
        deployer.RunTask("clean_old_log_files");
        if (!deployer.RunTask("installation_update")) return false;
        if (!full_check) {
          TaskInitializer args{vector<path>{deployer.user_data_dir,
                                          deployer.shared_data_dir}};
          if (!deployer.RunTask("detect_modifications", args)) return false;
          LOG(INFO) << "changes detected; starting maintenance.";
        }
        return true;
      });
}

an<const Deployer::WorkReceipt> StartUserDataSyncWithReceipt() {
  LoadModules(kDeployerModules);
  return Service::instance().deployer().StartMaintenanceBatch(
      {"installation_update", "backup_config_files", "user_dict_sync"},
      [] {
        Service::instance().CleanupAllSessions();
        return true;
      });
}

path Deployer::user_data_sync_dir() const {
  return sync_dir / user_id;
}

}  // namespace rime
