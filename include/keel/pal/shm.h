// Keel L0 PAL：命名的共享内存段。
//
// 只需要三件事：创建、打开、映射。生命周期规则：
//   - Create 的一方负责销毁（shm_unlink；段进入「已 unlink 但仍有映射」状态后，
//     最后一个映射消失时内核回收）
//   - Open 的一方只映射，不销毁
//
// 名称不带前导斜杠；内部会补成 POSIX 形式（"/name"）。

#pragma once

#include <cstddef>
#include <optional>
#include <string>

namespace keel {
namespace pal {

class ShmSegment {
public:
    ShmSegment() = default;
    ~ShmSegment();

    ShmSegment(ShmSegment&& other) noexcept;
    ShmSegment& operator=(ShmSegment&& other) noexcept;
    ShmSegment(const ShmSegment&) = delete;
    ShmSegment& operator=(const ShmSegment&) = delete;

    /// 创建并清零指定大小的段。同名已存在时失败。
    static std::optional<ShmSegment> Create(const std::string& name, size_t bytes,
                                            bool hugepage = false);

    /// 打开已存在的段并映射。
    static std::optional<ShmSegment> Open(const std::string& name, size_t bytes,
                                          bool hugepage = false);

    /// 把 [offset, offset+length) 设为只读或恢复可写。失败返回 false。
    bool Protect(size_t offset, size_t length, bool read_only);

    void* data() const { return data_; }
    size_t size() const { return size_; }
    bool valid() const { return data_ != nullptr; }
    const std::string& name() const { return name_; }

    /// 显式销毁（仅创建者应调用）。析构时若仍是创建者会自动调用。
    void Unlink();

    /// 接管一个已经 Open 的段：析构时由本对象负责 shm_unlink。
    ///
    /// 只用于崩溃回收：创建者进程被 SIGKILL 后段名还在，新的发布者 Open
    /// 这个段继续用，同时把"名字归我销毁"的责任接过来（见 Publisher::Create）。
    /// 对 Create 出来的段是空操作（它本来就是 owner）。
    void Adopt() {
        if (data_ != nullptr)
            owner_ = true;
    }

    /// 放弃销毁责任，析构只解除映射。用来模拟“创建者已死、名字还在”的段。
    void Relinquish() { owner_ = false; }

private:
    void Close();

    std::string name_;
    void* data_ = nullptr;
    size_t size_ = 0;
    bool owner_ = false;

    int fd_ = -1;
};

}  // namespace pal
}  // namespace keel
