// Keel 录制与回放：把通道数据按原始时序落盘，之后按时间戳回放。
//
// 设计目标（对应 docs/14-test-matrix.md 的 T-X-REC）：
//   - 写路径尽量不阻塞生产者：默认每条记录不 fsync，一次 Append 只做
//     "拼帧 + CRC + 写流"，不分配大缓冲、不做文件 seek。
//   - 读路径能顺序读、能按时间戳定位、能按通道过滤。
//   - 磁盘上的任何损坏都不能被当成数据返回：每条记录用 CRC-32C 保护。
//   - 写者崩溃最多丢掉用户态缓冲里的尾部；已完整写入的记录仍可读。
//
// 文件格式 v1（多字节字段一律小端，与 keel/e2e.h 的约定一致）：
//
//   文件头（12 字节）
//     偏移 0..7   魔数 "KEELREC\0"
//     偏移 8..11  版本 u32，本实现 = 1
//
//   记录（顺序追加，没有文件尾索引；长度字段自描述，因此可以流式写）
//     偏移 +0    u32 frame_size   长度字段之后、本记录剩余的字节数
//     偏移 +4    u32 channel_len  通道名字节数
//     偏移 +8    u32 payload_len  载荷字节数
//     偏移 +12   u64 seq          生产者序号（原样保存）
//     偏移 +20   u64 ts_ns        生产者时间戳（原样保存）
//     偏移 +28   u8  channel[channel_len]
//     偏移 ...   u8  payload[payload_len]
//     偏移 ...   u32 crc32c
//
//   不变量：
//     frame_size = 28 + channel_len + payload_len
//     记录总字节 = 4 + frame_size
//     CRC 覆盖 [frame_size 字段 .. payload 末尾]，共 frame_size 字节。
//     **长度字段本身也在 CRC 输入里**，所以坏掉的 frame_size 不会成为新的
//     解帧边界，而是直接判 CRC 失败；crc 字段自身不在输入里。
//
// 截断与损坏的判定（读侧）：
//   - 记录长度字段不足 4 字节，或 frame_size 声称的字节数没有读满：
//     报"截断"，此前已经读出的完整记录不受影响。
//   - frame_size 越界（< 28 或 > kMaxFrameBytes，后者 256 MiB）、长度字段
//     自相矛盾、CRC 不符：报"损坏"。
//   - 一旦判错，Player 进入终止状态，不再继续读：帧边界已不可信，强行
//     前进可能把垃圾当记录。需要从头重读时调用 SeekTime()，它会重新定位。
//   - 文件恰好在记录边界结束是**正常 EOF**，error() 保持为空。
//
// 时间戳回放：
//   - 文件里不写时间索引（允许纯流式写）。SeekTime() 从数据区顺序扫描，
//     找到文件顺序上第一条 ts_ns >= 目标且匹配通道过滤的记录，再把读位置
//     退回该记录开头；随后 Next() 返回这一条。
//   - 时间戳不要求单调；SeekTime 找的是"文件顺序上的第一条"，不是最小值。
//   - 单次 SeekTime 是 O(文件大小) 的；GB 级录制需要额外的内存/旁路索引，
//     这属于本实现的已知限制。
//
// 定时回放（Player 的 replay 模式，见 docs/43-replay.md）：
//   Player 有两种互斥的用法：
//     1) 顺序读取：Open(path) + Next(Record*)。只解帧，不做时序调度；
//        keel-cli analyze、fuzz_recorder 与 recorder_test 用的是这一条，
//        行为与最初版本一致。
//     2) 定时回放：Open(path, Config, error) + Next(Item&, now_ns)。把记录
//        按录制时的相对时序重新交出来，支持倍速与 preserve_timing=false。
//   决策（论证与实测见 docs/43-replay.md）：
//     - 时间戳重基：record_ts_ns = ts_ns - 录制里最小的 ts_ns；默认
//       target_ns = 首次 Next 的 now_ns + record_ts_ns / speed。也就是说
//       "从按下回放的那一刻起，按原时序重放"，而不是把录制时的绝对单调钟
//       时刻交给读者。rebase_timestamps=false 时 target 留在录制时钟域
//       （base + 相对时间/speed），只适合调用方的 now_ns 与录制同源
//       （仿真时钟、共享 trace 时钟）的场景。
//     - 序号原样保留：不改写 seq、不重新 Seal。从录制开头完整回放时 E2E
//       的 seq 天然连续（kLost=0）；从中间跳转回放时，预期会出现
//       "跳过的帧数"个 kLost，调用方应把 Checker 的 initial_seq 设成第一条
//       Item.seq 来对齐。序号是证据的一部分，重编号会掩盖真实的丢帧。
//     - 多通道：录制是单写者按发布顺序追加的，文件顺序就是跨通道的相对
//       顺序。回放只维护一个文件游标，不做按通道重排。
//     - 倍速与背压：target = anchor + (ts - base) / speed。机器跟不上时
//       **不丢帧**，只是多帧同时到期（仍按文件顺序逐帧交出），所以回放会
//       滞后而不是改变数据。要测吞吐上限就关掉 preserve_timing。
//     - Open 会顺序扫描并校验整份录制（长度/CRC/截断），因此 total_frames()
//       在 Open 返回时已经准确；损坏文件在 Open 阶段失败，错误信息带偏移。
//
// 线程模型：
//   - Recorder 单写者、Player 单读者；均不加锁，不要跨线程并发调用同一对象。
//   - Recorder 与 Player 都用普通 fopen 打开文件，不提供跨进程写者互斥：
//     同一路径只应有一个录制器，这是调用方的约定（POSIX 没有可移植的强制
//     写者独占手段）。
//
// 错误模型：
//   - 所有 IO 失败都通过返回值 + error() 报告，不主动抛异常；工厂失败返回
//     nullptr，原因放在 last_create_error() / last_open_error()（线程局部，
//     便于测试与日志定位）。
//   - 大帧缓冲用 nothrow new 分配，失败转换成返回值 + error()。
//
// 本模块 header-only，只依赖标准库与 keel/e2e.h，不依赖 PAL，也不需要链接
// 任何源文件。

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "keel/e2e.h"

#include <cmath>
#include <limits>
#include <optional>

#include <sys/types.h>
#include <unistd.h>

namespace keel {

/// 一条记录：通道名 + 序号 + 时间戳 + 载荷。
struct Record {
    std::string channel;
    uint64_t seq = 0;
    uint64_t ts_ns = 0;
    std::vector<uint8_t> payload;
};

namespace recorder_detail {

// 文件头。
inline constexpr uint8_t kMagic[8] = {0x4B, 0x45, 0x45, 0x4C,
                                      0x52, 0x45, 0x43, 0x00};  // "KEELREC\0"
inline constexpr uint32_t kVersion = 1;
inline constexpr size_t kFileHeaderSize = 12;  // 8 字节魔数 + 4 字节版本

// 记录布局。kFixedBodySize 是 channel 之前的定长字段：channel_len(4) +
// payload_len(4) + seq(8) + ts_ns(8)；kFrameOverhead 再算上末尾 crc(4)。
inline constexpr size_t kLengthFieldSize = 4;
inline constexpr size_t kFixedBodySize = 24;
inline constexpr size_t kCrcSize = 4;
inline constexpr size_t kFrameOverhead = kFixedBodySize + kCrcSize;         // 28
inline constexpr size_t kRecordPrefix = kLengthFieldSize + kFixedBodySize;  // 28

/// 单帧上限。1 MB 的激光/图像帧远小于它；上限存在的意义是别让一个坏掉的
/// 长度字段诱导读侧分配 4 GiB。
inline constexpr size_t kMaxFrameBytes = 256u * 1024u * 1024u;

/// stdio 缓冲大小。写侧攒批减少系统调用；读侧同理减少小 fread 的次数。
inline constexpr size_t kStreamBufferBytes = 1024u * 1024u;

// ---------------------------------------------------------------- 端序

inline uint32_t LoadLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t LoadLe64(const uint8_t* p) {
    return static_cast<uint64_t>(LoadLe32(p)) | (static_cast<uint64_t>(LoadLe32(p + 4)) << 32);
}

inline void StoreLe32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

inline void StoreLe64(uint8_t* p, uint64_t v) {
    StoreLe32(p, static_cast<uint32_t>(v & 0xFFFFFFFFu));
    StoreLe32(p + 4, static_cast<uint32_t>(v >> 32));
}

// ---------------------------------------------------------------- 平台文件 IO

/// 打开文件（二进制读写）。不提供跨进程写者互斥，见文件头的线程模型。
inline std::FILE* OpenFile(const char* path, bool for_write) {
    return std::fopen(path, for_write ? "wb" : "rb");
}

/// 设置 stdio 缓冲；失败时退回默认缓冲，不影响正确性，故忽略返回值。
inline void SetStreamBuffer(std::FILE* file) {
    (void)std::setvbuf(file, nullptr, _IOFBF, kStreamBufferBytes);
}

/// 绝对定位。用 fseeko + off_t（64 位），保证 > 2 GiB 的录制也能 SeekTime。
inline bool SeekFile(std::FILE* file, uint64_t offset) {
    return ::fseeko(file, static_cast<off_t>(offset), SEEK_SET) == 0;
}

/// 把已 flush 的 stdio 缓冲刷到磁盘。
inline bool CommitFile(std::FILE* file) {
    return ::fsync(::fileno(file)) == 0;
}

// 工厂失败原因是"最后一次 Open/Create"的线程局部诊断信息：工厂返回的是
// nullptr，没有对象可以承载 error()。
inline std::string& RecorderCreateErrorStorage() {
    static thread_local std::string error;
    return error;
}

inline std::string& PlayerOpenErrorStorage() {
    static thread_local std::string error;
    return error;
}

}  // namespace recorder_detail

/// 写入器：追加写，带索引。
///
/// "索引"指内存里的 count / bytes_written 累计量与每条记录的 seq 字段；
/// 文件里不写尾部索引（见文件格式说明），因此写路径是纯追加、无 seek。
class Recorder {
public:
    struct Options {
        std::string path;
        bool fsync_per_record = false;  // 默认不 fsync（快），崩溃可丢尾部
        size_t max_bytes = 0;           // 0 = 不限；含 12 字节文件头
    };

    /// 创建/截断录制文件并写入文件头。失败返回 nullptr，原因见
    /// last_create_error()。
    static std::unique_ptr<Recorder> Create(const Options& opts) {
        recorder_detail::RecorderCreateErrorStorage().clear();
        if (opts.path.empty()) {
            SetCreateError("录制路径为空");
            return nullptr;
        }
        if (opts.max_bytes != 0 && opts.max_bytes < recorder_detail::kFileHeaderSize) {
            SetCreateError("max_bytes 不能小于 " +
                           std::to_string(recorder_detail::kFileHeaderSize) + " 字节文件头");
            return nullptr;
        }

        std::FILE* file = recorder_detail::OpenFile(opts.path.c_str(), /*for_write=*/true);
        if (file == nullptr) {
            SetCreateError("无法创建录制文件 \"" + opts.path + "\"");
            return nullptr;
        }
        recorder_detail::SetStreamBuffer(file);

        std::unique_ptr<Recorder> recorder(new (std::nothrow) Recorder());
        if (!recorder) {
            (void)std::fclose(file);
            SetCreateError("内存不足，无法创建 Recorder");
            return nullptr;
        }
        recorder->opts_ = opts;
        recorder->file_ = file;

        uint8_t header[recorder_detail::kFileHeaderSize] = {};
        std::memcpy(header, recorder_detail::kMagic, sizeof recorder_detail::kMagic);
        recorder_detail::StoreLe32(header + 8, recorder_detail::kVersion);
        // 文件头立刻 flush：即便后续一条都没写就崩溃，磁盘上也留下一个
        // 可被 Open 识别的空录制，而不是 0 字节的"随机文件"。
        if (std::fwrite(header, 1, sizeof header, file) != sizeof header ||
            std::fflush(file) != 0) {
            (void)std::fclose(file);
            recorder->file_ = nullptr;
            SetCreateError("写入录制文件头失败 \"" + opts.path + "\"");
            return nullptr;
        }
        recorder->bytes_written_ = recorder_detail::kFileHeaderSize;
        return recorder;
    }

    ~Recorder() { (void)Close(); }

    Recorder(const Recorder&) = delete;
    Recorder& operator=(const Recorder&) = delete;

    /// 追加一条。返回 false 表示失败：磁盘满/IO 错误会锁定 Recorder
    /// （后续 Append 全部失败）；超过 max_bytes 只拒绝本条，之后仍可写更小
    /// 的记录。失败原因见 error()。
    ///
    /// fsync_per_record 下 fsync 失败时，记录字节可能已经写进流里，但返回值
    /// 是 false 且 Recorder 被锁定；不要重试，否则会在文件里留下重复记录。
    bool Append(const Record& r) {
        if (file_ == nullptr) {
            if (!failed_) {
                SetError("Recorder 已关闭，无法追加");
            }
            return false;
        }
        if (failed_) {
            return false;
        }
        error_.clear();

        const size_t channel_len = r.channel.size();
        const size_t payload_len = r.payload.size();
        if (channel_len > recorder_detail::kMaxFrameBytes - recorder_detail::kFrameOverhead ||
            payload_len >
                recorder_detail::kMaxFrameBytes - recorder_detail::kFrameOverhead - channel_len) {
            SetError("单条记录超过 " + std::to_string(recorder_detail::kMaxFrameBytes) +
                     " 字节上限");
            return false;
        }

        const size_t frame_size = recorder_detail::kFrameOverhead + channel_len + payload_len;
        const size_t total = recorder_detail::kLengthFieldSize + frame_size;

        if (opts_.max_bytes != 0) {
            const uint64_t remaining =
                bytes_written_ < opts_.max_bytes ? opts_.max_bytes - bytes_written_ : 0;
            if (static_cast<uint64_t>(total) > remaining) {
                SetError("超过 max_bytes 上限：已写 " + std::to_string(bytes_written_) +
                         " 字节，本条 " + std::to_string(total) + " 字节，上限 " +
                         std::to_string(opts_.max_bytes) + " 字节");
                return false;
            }
        }

        // 28 字节定长前缀：长度字段 + channel_len + payload_len + seq + ts。
        uint8_t head[recorder_detail::kRecordPrefix] = {};
        recorder_detail::StoreLe32(head + 0, static_cast<uint32_t>(frame_size));
        recorder_detail::StoreLe32(head + 4, static_cast<uint32_t>(channel_len));
        recorder_detail::StoreLe32(head + 8, static_cast<uint32_t>(payload_len));
        recorder_detail::StoreLe64(head + 12, r.seq);
        recorder_detail::StoreLe64(head + 20, r.ts_ns);

        // 与读侧的"一遍 CRC"等价：CRC(a||b) == CRC(b, CRC(a))。
        uint32_t crc = e2e::Crc32c(head, sizeof head);
        crc = e2e::Crc32c(r.channel.data(), channel_len, crc);
        crc = e2e::Crc32c(r.payload.data(), payload_len, crc);
        uint8_t crc_bytes[recorder_detail::kCrcSize] = {};
        recorder_detail::StoreLe32(crc_bytes, crc);

        if (!Write(head, sizeof head) || !Write(r.channel.data(), channel_len) ||
            !Write(r.payload.data(), payload_len) || !Write(crc_bytes, sizeof crc_bytes)) {
            return false;
        }

        ++count_;
        bytes_written_ += static_cast<uint64_t>(total);

        if (opts_.fsync_per_record && !Sync()) {
            return false;
        }
        return true;
    }

    /// 刷新并关闭。Close 会做一次 fsync：成功返回意味着已写记录落盘。
    /// 若此前的写入已经失败，Close 仍会尽力关闭文件，但返回 false。
    /// 幂等：重复调用返回"录制是否仍然可信"。
    bool Close() {
        if (file_ == nullptr) {
            return !failed_;
        }
        bool ok = !failed_;

        if (std::fflush(file_) != 0) {
            ok = false;
            failed_ = true;
            if (error_.empty()) {
                SetError("关闭前刷新录制文件失败 \"" + opts_.path + "\"");
            }
        } else if (!recorder_detail::CommitFile(file_)) {
            ok = false;
            failed_ = true;
            if (error_.empty()) {
                SetError("关闭前 fsync 录制文件失败 \"" + opts_.path + "\"");
            }
        }

        if (std::fclose(file_) != 0) {
            ok = false;
            failed_ = true;
            if (error_.empty()) {
                SetError("关闭录制文件失败 \"" + opts_.path + "\"");
            }
        }
        file_ = nullptr;
        return ok;
    }

    uint64_t count() const { return count_; }

    /// 已逻辑写入的字节数，含 12 字节文件头；不含被 max_bytes 拒绝的记录。
    /// 部分写失败时可能小于实际文件大小（尾部是半条记录）。
    uint64_t bytes_written() const { return bytes_written_; }

    const std::string& error() const { return error_; }

    /// 最近一次 Create 失败的原因；Create 成功时清空。线程局部。
    static const std::string& last_create_error() {
        return recorder_detail::RecorderCreateErrorStorage();
    }

private:
    Recorder() = default;

    static void SetCreateError(std::string message) {
        recorder_detail::RecorderCreateErrorStorage() = std::move(message);
    }

    void SetError(std::string message) { error_ = std::move(message); }

    bool Write(const void* data, size_t size) {
        if (size == 0) {
            return true;
        }
        if (std::fwrite(data, 1, size, file_) == size) {
            return true;
        }
        failed_ = true;
        SetError("写入录制文件失败（磁盘已满或 IO 错误）\"" + opts_.path + "\"");
        return false;
    }

    /// fflush + fsync，供 fsync_per_record 使用。
    bool Sync() {
        if (std::fflush(file_) != 0) {
            failed_ = true;
            SetError("刷新录制文件失败 \"" + opts_.path + "\"");
            return false;
        }
        if (!recorder_detail::CommitFile(file_)) {
            failed_ = true;
            SetError("fsync 录制文件失败 \"" + opts_.path + "\"");
            return false;
        }
        return true;
    }

    Options opts_;
    std::FILE* file_ = nullptr;
    std::string error_;
    uint64_t count_ = 0;
    uint64_t bytes_written_ = 0;
    bool failed_ = false;
};

/// 读取器：顺序读 + 按时间戳定时回放。
///
/// 单读者、无锁。两种模式：
///   - 顺序读取（Open(path)）：Open 只校验文件头；记录在 Next 时才解帧并
///     验 CRC。这是 analyze/fuzz 使用的低层路径。
///   - 定时回放（Open(path, Config, error)）：Open 顺序扫描整份文件、校验
///     全部记录，准备好 total_frames()；Next(Item&, now_ns) 按录制相对时序
///     交出帧。细节与决策见文件头与 docs/43-replay.md。
class Player {
public:
    /// 定时回放的配置。
    struct Config {
        double speed = 1.0;             ///< 倍速；必须有限且 > 0，否则 Open 失败
        bool preserve_timing = true;    ///< true=按录制时序；false=尽快灌完
        bool rebase_timestamps = true;  ///< true=target 重基到首个 Next 的 now_ns
    };

    /// 回放交出的一帧。
    ///
    /// data 指向 Player 内部缓冲，**在下一次 Next/SeekToRecordTime 或对象
    /// 析构后失效**；要跨调用保存就自己拷贝。零长度载荷时 data 可能为
    /// nullptr，len 为 0。
    struct Item {
        std::string channel;
        const std::byte* data = nullptr;
        size_t len = 0;
        uint64_t seq = 0;           ///< 原始序号（对齐 e2e::Checker 用）
        uint64_t record_ts_ns = 0;  ///< 相对录制起点的时刻（未按 speed 缩放）
        uint64_t target_ns = 0;     ///< 应发布的时刻（重基 + 按 speed 缩放）
    };

    /// 打开录制文件并校验魔数/版本。失败返回 nullptr，原因见
    /// last_open_error()。
    static std::unique_ptr<Player> Open(const std::string& path) {
        recorder_detail::PlayerOpenErrorStorage().clear();
        if (path.empty()) {
            SetOpenError("录制路径为空");
            return nullptr;
        }

        std::FILE* file = recorder_detail::OpenFile(path.c_str(), /*for_write=*/false);
        if (file == nullptr) {
            SetOpenError("无法打开录制文件 \"" + path + "\"");
            return nullptr;
        }
        recorder_detail::SetStreamBuffer(file);

        uint8_t header[recorder_detail::kFileHeaderSize] = {};
        const size_t got = std::fread(header, 1, sizeof header, file);
        if (got != sizeof header) {
            std::string reason;
            if (std::ferror(file) != 0) {
                reason = "读取录制文件头失败";
            } else if (got == 0) {
                reason = "录制文件为空";
            } else {
                reason = "录制文件头被截断（truncated，需要 " +
                         std::to_string(recorder_detail::kFileHeaderSize) + " 字节，实际 " +
                         std::to_string(got) + " 字节）";
            }
            (void)std::fclose(file);
            SetOpenError(reason + " \"" + path + "\"");
            return nullptr;
        }

        if (std::memcmp(header, recorder_detail::kMagic, sizeof recorder_detail::kMagic) != 0) {
            (void)std::fclose(file);
            SetOpenError("不是 Keel 录制文件（魔数/magic 不匹配）\"" + path + "\"");
            return nullptr;
        }

        const uint32_t version = recorder_detail::LoadLe32(header + 8);
        if (version != recorder_detail::kVersion) {
            (void)std::fclose(file);
            SetOpenError("不支持的录制格式版本 " + std::to_string(version) + "（本实现支持 " +
                         std::to_string(recorder_detail::kVersion) + "）\"" + path + "\"");
            return nullptr;
        }

        std::unique_ptr<Player> player(new (std::nothrow) Player());
        if (!player) {
            (void)std::fclose(file);
            SetOpenError("内存不足，无法创建 Player");
            return nullptr;
        }
        player->file_ = file;
        player->path_ = path;
        player->offset_ = recorder_detail::kFileHeaderSize;
        return player;
    }

    /// 以定时回放模式打开：校验文件头后顺序扫描整份录制（解码每条记录并
    /// 验 CRC），所以损坏/截断会在 Open 阶段失败并给出偏移。成功时
    /// *error 被清空；失败返回 nullopt，原因写入 *error（若非空）并同时
    /// 记录在 last_open_error()。
    static std::optional<Player> Open(const std::string& path, const Config& config,
                                      std::string* error) {
        recorder_detail::PlayerOpenErrorStorage().clear();
        std::string message;
        if (!ValidateConfig(config, &message)) {
            SetReplayOpenError(message, error);
            return std::nullopt;
        }
        std::unique_ptr<Player> source = Open(path);
        if (!source) {
            const std::string reason = last_open_error();
            SetReplayOpenError(reason, error);
            return std::nullopt;
        }

        Player player(std::move(*source));
        player.replay_mode_ = true;
        player.config_ = config;
        if (!player.ScanForReplay()) {
            const std::string reason = player.error();
            SetReplayOpenError(reason, error);
            return std::nullopt;
        }
        if (error != nullptr) {
            error->clear();
        }
        return player;
    }

    /// 便捷重载：见上。要求 path 非空。
    static std::optional<Player> Open(const char* path, const Config& config, std::string* error) {
        return Open(std::string(path != nullptr ? path : ""), config, error);
    }

    ~Player() {
        if (file_ != nullptr) {
            (void)std::fclose(file_);
            file_ = nullptr;
        }
    }

    Player(const Player&) = delete;
    Player& operator=(const Player&) = delete;

    /// 可移动：定时回放的 Open 按值返回 std::optional<Player>，需要移动构造。
    /// 移动后源对象不再持有文件，不能继续读。
    Player(Player&& other) noexcept { MoveFrom(other); }
    Player& operator=(Player&& other) noexcept {
        if (this != &other) {
            if (file_ != nullptr) {
                (void)std::fclose(file_);
                file_ = nullptr;
            }
            MoveFrom(other);
        }
        return *this;
    }

    /// 读下一条（已按通道过滤）。false = 正常结束或出错；出错时 error() 非空，
    /// 且 *out 被清成空记录，绝不返回未通过 CRC 的数据。
    bool Next(Record* out) {
        if (out == nullptr) {
            SetError("Player::Next 的 out 参数为空");
            return false;
        }
        if (replay_mode_) {
            SetError("Player 处于定时回放模式：请用 Next(Item&, now_ns)");
            return false;
        }
        ClearRecord(out);
        if (file_ == nullptr) {
            SetError("Player 未打开");
            return false;
        }
        if (failed_) {
            return false;
        }

        for (;;) {
            const ReadResult result = ReadRecord(out);
            if (result == ReadResult::kEof) {
                ClearRecord(out);
                finished_ = true;
                return false;
            }
            if (result == ReadResult::kError) {
                ClearRecord(out);
                finished_ = true;
                return false;
            }
            if (MatchesFilter(out->channel)) {
                return true;
            }
            // 被过滤掉的记录继续往后读；out 会被下一条覆盖。
        }
    }

    /// 定时回放：若下一帧已到期（target_ns <= now_ns）或
    /// preserve_timing=false，把它写进 *out 并返回 true；否则返回 false，
    /// 并把 **out.target_ns 写成下一帧的应发布时刻**（其余字段为空/0），
    /// 调用方据此睡到那个时刻。finished() 或出错时返回 false 且 out 全空。
    ///
    /// 语义细节：
    ///   - 第一帧的 target 就是首次调用传入的 now_ns（重基锚点），因此第一次
    ///     调用一定拿得到帧（除非文件为空）。
    ///   - 到期判断只看 now_ns，不读时钟，方便用虚拟时钟做确定性测试。
    ///   - 机器跟不上（now_ns 远晚于 target）时不丢帧：多帧同时到期，按文件
    ///     顺序逐帧返回，每帧的 target_ns 仍是它"本该"发布的时刻。
    bool Next(Item& out, uint64_t now_ns) {
        ClearItem(&out);
        if (!replay_mode_) {
            SetError("Next(Item&, now_ns) 只在定时回放模式（Open(path, Config, error)）可用");
            return false;
        }
        if (finished_) {
            return false;
        }
        if (!LoadPendingRecord()) {
            return false;
        }

        const uint64_t record_ts = RelativeTs(pending_record_.ts_ns);
        const uint64_t scaled_ts = ScaleNs(record_ts);
        if (!anchored_) {
            // 首次交付：把锚点定成"这一帧此刻到期"，而不是 Open 时刻或
            // 录制时的绝对钟。seek 后也会重新锚定。
            anchored_ = true;
            anchor_ns_ = now_ns >= scaled_ts ? now_ns - scaled_ts : 0;
        }
        const uint64_t target =
            config_.rebase_timestamps ? anchor_ns_ + scaled_ts : base_ts_ns_ + scaled_ts;

        if (config_.preserve_timing && now_ns < target) {
            out.record_ts_ns = record_ts;
            out.target_ns = target;
            return false;
        }

        out.channel = pending_record_.channel;
        out.data = reinterpret_cast<const std::byte*>(pending_record_.payload.data());
        out.len = pending_record_.payload.size();
        out.seq = pending_record_.seq;
        out.record_ts_ns = record_ts;
        out.target_ns = target;
        have_pending_ = false;
        ++played_frames_;
        if (!seeked_) {
            // 没有跳转时 played == total 就正好是最后一条；可以立刻报完成，
            // 不必让调用方多调一次拿到 EOF。跳转后 played 不再对应"剩余"，
            // 只能靠 EOF 判完成。
            finished_ = (played_frames_ == total_frames_);
        }
        return true;
    }

    /// 是否已经交完（定时回放）或流已终止（顺序读取）。出错后也为 true，
    /// 此时 error() 非空。
    bool finished() const { return finished_; }

    /// 录制文件里的总帧数：定时回放模式在 Open 扫描时算好；顺序读取模式
    /// 不知道（返回 0，只有 Open 后扫描全文件才能知道）。
    size_t total_frames() const { return total_frames_; }

    /// 本次 Open 之后实际交给调用方的帧数（跳转不回退，含跳转前的帧）。
    size_t played_frames() const { return played_frames_; }

    /// 定时回放：跳到录制内相对时刻 record_ts_ns，并让定位到的那一帧在
    /// now_ns 到期（rebase_timestamps=true 时）。定位规则与 SeekTime 相同：
    /// 文件顺序上第一条 ts >= base + record_ts_ns 的记录。
    /// 跳转不回退 played_frames()，total_frames() 仍是整份录制的帧数。
    /// 失败返回 false，原因见 error()。
    bool SeekToRecordTime(uint64_t record_ts_ns, uint64_t now_ns) {
        if (!replay_mode_) {
            SetError("SeekToRecordTime 只在定时回放模式下可用");
            return false;
        }
        if (record_ts_ns > std::numeric_limits<uint64_t>::max() - base_ts_ns_) {
            SetError("SeekToRecordTime 目标相对时刻溢出");
            return false;
        }
        have_pending_ = false;
        finished_ = false;
        anchored_ = false;
        seeked_ = true;
        if (!SeekRaw(base_ts_ns_ + record_ts_ns)) {
            return false;
        }
        if (!LoadPendingRecord()) {
            if (error_.empty()) {
                SetError("跳转后读取记录失败");
            }
            return false;
        }
        if (config_.rebase_timestamps) {
            const uint64_t scaled_ts = ScaleNs(RelativeTs(pending_record_.ts_ns));
            anchor_ns_ = now_ns >= scaled_ts ? now_ns - scaled_ts : 0;
            anchored_ = true;
        }
        return true;
    }

    /// 录制内相对时间的上界（最后一条记录 - 最早一条记录）。顺序读取模式
    /// 在扫描前返回 0。
    uint64_t duration_ns() const {
        return end_ts_ns_ >= base_ts_ns_ ? end_ts_ns_ - base_ts_ns_ : 0;
    }

    /// 录制里最早/最晚的原始时间戳（定时回放模式在 Open 时算好）。
    uint64_t base_ts_ns() const { return base_ts_ns_; }
    uint64_t end_ts_ns() const { return end_ts_ns_; }

    /// 是否处于定时回放模式。
    bool replay_mode() const { return replay_mode_; }

    /// 定时回放使用的配置。
    const Config& config() const { return config_; }

    /// 定位到文件顺序上第一条 ts_ns >= 目标且匹配当前通道过滤的记录；
    /// 成功时读位置停在该记录开头，下一次 Next 返回它。失败返回 false。
    ///
    /// 这是顺序扫描（O(文件大小)），因为文件里不存索引。
    bool SeekTime(uint64_t ts_ns) {
        if (replay_mode_) {
            SetError("顺序读取的 SeekTime 在定时回放模式下不可用：请用 SeekToRecordTime()");
            return false;
        }
        finished_ = false;
        return SeekRaw(ts_ns);
    }

    /// 通道名过滤（空 = 不过滤）。过滤只影响后续 Next/SeekTime，不改变
    /// 当前读位置；配合 SeekTime(0) 即"从指定通道的开头回放"。
    void SetChannelFilter(std::vector<std::string> channels) { filter_ = std::move(channels); }

    const std::string& error() const { return error_; }

    /// 最近一次 Open 失败的原因；Open 成功时清空。线程局部。
    static const std::string& last_open_error() {
        return recorder_detail::PlayerOpenErrorStorage();
    }

private:
    enum class ReadResult {
        kOk,
        kEof,
        kError,
    };

    Player() = default;

    static void SetOpenError(std::string message) {
        recorder_detail::PlayerOpenErrorStorage() = std::move(message);
    }

    static void SetReplayOpenError(const std::string& message, std::string* error) {
        recorder_detail::PlayerOpenErrorStorage() = message;
        if (error != nullptr) {
            *error = message;
        }
    }

    static bool ValidateConfig(const Config& config, std::string* error) {
        if (!std::isfinite(config.speed) || config.speed <= 0.0) {
            *error = "回放速度 speed 必须是有限的正数（当前 " + std::to_string(config.speed) + "）";
            return false;
        }
        return true;
    }

    void SetError(std::string message) { error_ = std::move(message); }

    static void ClearRecord(Record* out) {
        out->channel.clear();
        out->seq = 0;
        out->ts_ns = 0;
        out->payload.clear();
    }

    static void ClearItem(Item* out) {
        out->channel.clear();
        out->data = nullptr;
        out->len = 0;
        out->seq = 0;
        out->record_ts_ns = 0;
        out->target_ns = 0;
    }

    void MoveFrom(Player& other) noexcept {
        file_ = other.file_;
        other.file_ = nullptr;
        path_ = std::move(other.path_);
        error_ = std::move(other.error_);
        filter_ = std::move(other.filter_);
        frame_ = std::move(other.frame_);
        frame_capacity_ = other.frame_capacity_;
        other.frame_capacity_ = 0;
        offset_ = other.offset_;
        failed_ = other.failed_;
        replay_mode_ = other.replay_mode_;
        config_ = other.config_;
        finished_ = other.finished_;
        total_frames_ = other.total_frames_;
        played_frames_ = other.played_frames_;
        base_ts_ns_ = other.base_ts_ns_;
        end_ts_ns_ = other.end_ts_ns_;
        have_pending_ = other.have_pending_;
        pending_record_ = std::move(other.pending_record_);
        anchored_ = other.anchored_;
        anchor_ns_ = other.anchor_ns_;
        seeked_ = other.seeked_;
        other.finished_ = true;
        other.have_pending_ = false;
    }

    /// 定时回放：把时间戳换成"相对录制起点"的纳秒数（Open 扫描时取的是
    /// 最小值，所以结果一定 >= 0）。
    uint64_t RelativeTs(uint64_t ts_ns) const {
        return ts_ns >= base_ts_ns_ ? ts_ns - base_ts_ns_ : 0;
    }

    /// 按倍速缩放相对时间。speed == 1.0 时走整数原样返回，避免浮点误差；
    /// speed < 1 时结果可能超过 uint64，饱和到最大值而不是 UB。
    uint64_t ScaleNs(uint64_t rel_ns) const {
        if (config_.speed == 1.0) {
            return rel_ns;
        }
        const long double scaled =
            static_cast<long double>(rel_ns) / static_cast<long double>(config_.speed);
        if (scaled >= static_cast<long double>(std::numeric_limits<uint64_t>::max())) {
            return std::numeric_limits<uint64_t>::max();
        }
        return static_cast<uint64_t>(scaled);
    }

    /// 顺序扫描整份录制：统计帧数、时间戳范围，并让每条记录都过一遍 CRC。
    /// 任何损坏/截断都在这里失败（error_ 里带偏移）。
    bool ScanForReplay() {
        total_frames_ = 0;
        played_frames_ = 0;
        have_pending_ = false;
        anchored_ = false;
        seeked_ = false;
        finished_ = false;

        bool have_ts = false;
        uint64_t min_ts = 0;
        uint64_t max_ts = 0;
        Record scratch;
        for (;;) {
            const ReadResult result = ReadRecord(&scratch, /*materialize_payload=*/false);
            if (result == ReadResult::kEof) {
                break;
            }
            if (result == ReadResult::kError) {
                error_ = "回放打开失败：" + error_;
                return false;
            }
            if (!have_ts || scratch.ts_ns < min_ts) {
                min_ts = scratch.ts_ns;
            }
            if (!have_ts || scratch.ts_ns > max_ts) {
                max_ts = scratch.ts_ns;
            }
            have_ts = true;
            ++total_frames_;
        }
        base_ts_ns_ = have_ts ? min_ts : 0;
        end_ts_ns_ = have_ts ? max_ts : 0;
        if (!Rewind()) {
            return false;
        }
        finished_ = (total_frames_ == 0);
        return true;
    }

    /// 确保 pending_record_ 里有一条待交付/待判断的记录。EOF 时置 finished_。
    bool LoadPendingRecord() {
        if (have_pending_) {
            return true;
        }
        const ReadResult result = ReadRecord(&pending_record_);
        if (result == ReadResult::kEof) {
            finished_ = true;
            have_pending_ = false;
            return false;
        }
        if (result == ReadResult::kError) {
            finished_ = true;
            have_pending_ = false;
            return false;
        }
        have_pending_ = true;
        return true;
    }

    /// SeekTime / SeekToRecordTime 共用的定位实现。
    bool SeekRaw(uint64_t ts_ns) {
        if (file_ == nullptr) {
            SetError("Player 未打开");
            return false;
        }
        if (!Rewind()) {
            return false;
        }

        Record scratch;
        for (;;) {
            const uint64_t start = offset_;
            const ReadResult result = ReadRecord(&scratch, /*materialize_payload=*/false);
            if (result == ReadResult::kEof) {
                SetError("没有时间戳 >= " + std::to_string(ts_ns) + " 且匹配通道过滤的记录");
                return false;
            }
            if (result == ReadResult::kError) {
                return false;
            }
            if (scratch.ts_ns >= ts_ns && MatchesFilter(scratch.channel)) {
                if (!recorder_detail::SeekFile(file_, start)) {
                    failed_ = true;
                    SetError("定位到记录失败（偏移 " + std::to_string(start) + "）");
                    return false;
                }
                std::clearerr(file_);
                offset_ = start;
                failed_ = false;
                error_.clear();
                return true;
            }
        }
    }

    bool MatchesFilter(const std::string& channel) const {
        if (filter_.empty()) {
            return true;
        }
        return std::find(filter_.begin(), filter_.end(), channel) != filter_.end();
    }

    /// 重新定位到数据区，并清掉上一次的 EOF/错误状态。
    bool Rewind() {
        if (!recorder_detail::SeekFile(file_, recorder_detail::kFileHeaderSize)) {
            failed_ = true;
            SetError("无法定位到录制数据区 \"" + path_ + "\"");
            return false;
        }
        std::clearerr(file_);
        offset_ = recorder_detail::kFileHeaderSize;
        failed_ = false;
        error_.clear();
        return true;
    }

    /// 按 frame 大小扩容读缓冲。nothrow：大帧分配失败也走返回值。
    bool EnsureFrame(size_t frame_size) {
        const size_t needed = recorder_detail::kLengthFieldSize + frame_size;
        if (needed <= frame_capacity_) {
            return true;
        }
        std::unique_ptr<uint8_t[]> next(new (std::nothrow) uint8_t[needed]);
        if (!next) {
            failed_ = true;
            SetError("内存不足：无法分配 " + std::to_string(needed) + " 字节的记录缓冲");
            return false;
        }
        frame_ = std::move(next);
        frame_capacity_ = needed;
        return true;
    }

    /// 读一条原始记录（含 CRC 校验），不应用通道过滤。
    ///
    /// materialize_payload=false 时不拷贝载荷（只填 channel/seq/ts），供
    /// Open 扫描与 SeekTime 使用：它们只需要时间戳/通道名，不值得为整份
    /// 录制的每个载荷做一次拷贝。
    ReadResult ReadRecord(Record* out, bool materialize_payload = true) {
        const uint64_t start = offset_;

        uint8_t len_bytes[recorder_detail::kLengthFieldSize] = {};
        const size_t got_len = std::fread(len_bytes, 1, sizeof len_bytes, file_);
        if (got_len != sizeof len_bytes) {
            if (std::ferror(file_) != 0) {
                failed_ = true;
                SetError("读取记录长度失败（偏移 " + std::to_string(start) + "）\"" + path_ + "\"");
                return ReadResult::kError;
            }
            if (got_len == 0) {
                return ReadResult::kEof;
            }
            failed_ = true;
            SetError("文件在偏移 " + std::to_string(start) +
                     " 处截断（truncated）：记录长度字段只有 " + std::to_string(got_len) + "/" +
                     std::to_string(sizeof len_bytes) + " 字节");
            return ReadResult::kError;
        }

        const uint32_t frame_size = recorder_detail::LoadLe32(len_bytes);
        if (frame_size < recorder_detail::kFrameOverhead) {
            failed_ = true;
            SetError("文件在偏移 " + std::to_string(start) +
                     " 处损坏：frame_size=" + std::to_string(frame_size) + " 小于最小帧长 " +
                     std::to_string(recorder_detail::kFrameOverhead));
            return ReadResult::kError;
        }
        if (frame_size > recorder_detail::kMaxFrameBytes) {
            failed_ = true;
            SetError("文件在偏移 " + std::to_string(start) +
                     " 处损坏：frame_size=" + std::to_string(frame_size) + " 超过上限 " +
                     std::to_string(recorder_detail::kMaxFrameBytes));
            return ReadResult::kError;
        }
        if (!EnsureFrame(frame_size)) {
            return ReadResult::kError;
        }

        std::memcpy(frame_.get(), len_bytes, sizeof len_bytes);
        uint8_t* body = frame_.get() + recorder_detail::kLengthFieldSize;
        const size_t got_body = std::fread(body, 1, frame_size, file_);
        if (got_body != frame_size) {
            if (std::ferror(file_) != 0) {
                failed_ = true;
                SetError("读取记录体失败（偏移 " + std::to_string(start) + "）\"" + path_ + "\"");
                return ReadResult::kError;
            }
            failed_ = true;
            SetError("文件在偏移 " + std::to_string(start) + " 处截断（truncated）：记录体需要 " +
                     std::to_string(frame_size) + " 字节，实际只有 " + std::to_string(got_body) +
                     " 字节");
            return ReadResult::kError;
        }

        const uint32_t channel_len = recorder_detail::LoadLe32(body);
        const uint32_t payload_len = recorder_detail::LoadLe32(body + 4);
        const size_t lengths_total =
            static_cast<size_t>(frame_size) - recorder_detail::kFrameOverhead;
        if (channel_len > lengths_total || payload_len != lengths_total - channel_len) {
            failed_ = true;
            SetError("文件在偏移 " + std::to_string(start) +
                     " 处损坏：长度字段自相矛盾（frame_size=" + std::to_string(frame_size) +
                     "，channel_len=" + std::to_string(channel_len) +
                     "，payload_len=" + std::to_string(payload_len) + "）");
            return ReadResult::kError;
        }

        // CRC 输入是记录开头起 frame_size 字节：长度字段 + 24 字节定长 +
        // channel + payload；末尾 4 字节 crc 不在输入里。
        const uint32_t stored_crc = recorder_detail::LoadLe32(frame_.get() + frame_size);
        const uint32_t actual_crc = e2e::Crc32c(frame_.get(), frame_size);
        if (stored_crc != actual_crc) {
            failed_ = true;
            SetError("文件在偏移 " + std::to_string(start) + " 处损坏：记录 CRC32C 校验失败");
            return ReadResult::kError;
        }

        // CRC 通过之后才碰出参：任何损坏记录都不会以"数据"的形式交出去。
        out->channel.assign(reinterpret_cast<const char*>(body + recorder_detail::kFixedBodySize),
                            channel_len);
        out->seq = recorder_detail::LoadLe64(body + 8);
        out->ts_ns = recorder_detail::LoadLe64(body + 16);
        const uint8_t* payload = body + recorder_detail::kFixedBodySize + channel_len;
        if (materialize_payload) {
            out->payload.assign(payload, payload + payload_len);
        } else {
            out->payload.clear();
        }

        offset_ = start + recorder_detail::kLengthFieldSize + frame_size;
        return ReadResult::kOk;
    }

    std::FILE* file_ = nullptr;
    std::string path_;
    std::string error_;
    std::vector<std::string> filter_;
    std::unique_ptr<uint8_t[]> frame_;
    size_t frame_capacity_ = 0;
    uint64_t offset_ = recorder_detail::kFileHeaderSize;
    bool failed_ = false;

    // ---- 定时回放（replay 模式）----
    bool replay_mode_ = false;
    Config config_{};
    bool finished_ = false;
    size_t total_frames_ = 0;
    size_t played_frames_ = 0;
    uint64_t base_ts_ns_ = 0;
    uint64_t end_ts_ns_ = 0;
    bool have_pending_ = false;
    Record pending_record_;
    bool anchored_ = false;
    uint64_t anchor_ns_ = 0;
    bool seeked_ = false;
};

}  // namespace keel
