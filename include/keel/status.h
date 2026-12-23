// 新 API 的状态。不替换 ReadStatus / ContextCallResult：那些枚举已经在线上和测试里。
//
//   Status::kOk            成功
//   Status::kInvalid       参数不合法
//   Status::kTimeout       同机协调超时，没有提交
//   Status::kTypeMismatch  类型或布局不一致
//   Status::kRejected      策略拒绝（只读、越界、时钟不确定）
//   Status::kEmpty         没有新样本。这不是错误。

#pragma once

namespace keel {

enum class Status { kOk, kInvalid, kTimeout, kTypeMismatch, kRejected, kEmpty };

/// 端口和组件上下文交回给组件的结果。成功时不分配内存。
/// 隐式转成 bool 只表示“这一拍成功”，kEmpty 是 false，但不是失败。
struct Outcome {
    Status code = Status::kOk;

    operator bool() const { return code == Status::kOk; }
    bool empty() const { return code == Status::kEmpty; }
    bool failed() const { return code != Status::kOk && code != Status::kEmpty; }
};

template <typename T>
struct Result {
    Status status = Status::kInvalid;
    T value{};

    bool ok() const { return status == Status::kOk; }
    static Result Ok(T value) { return Result{Status::kOk, static_cast<T>(value)}; }
    static Result Fail(Status status) { return Result{status, T{}}; }
};

}  // namespace keel
