#include "server.hpp"
#include "word_cache.hpp"
#include "protocol_frame.hpp"

#include <iostream>
#include <string>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <ctime>
#include <chrono>
#include <thread>
#include <vector>
#include <atomic>
#include <iomanip>
#include <cerrno>
#include <csignal>       // sigaction / signal 处理
#include <unistd.h>      // close / usleep
#include <fcntl.h>       // fcntl / O_NONBLOCK
#include <sys/time.h>    // struct timeval
#include <sys/socket.h>  // socket / bind / listen / accept / recv / send
#include <netinet/in.h>  // sockaddr_in / htons / ntohs
#include <arpa/inet.h>   // inet_addr / inet_ntoa

using namespace std;

// 单连接接收循环的参数
namespace
{
    constexpr int RECV_CHUNK_SIZE = 4096;       // 单次 recv 读取上限
    constexpr int RECV_TIMEOUT_SEC = 10;        // 收发超时，recv 周期醒来检查心跳
    constexpr int64_t HEARTBEAT_KICK_SEC = 90; // 连续 90s 无任何报文判定为死连接
    constexpr size_t NAME_BUF_SIZE = 32;        // Msg::name 缓冲区大小（需容纳 20 字符用户名 + '\0'）
    constexpr size_t TEXT_BUF_SIZE = 1280;      // Msg::text 缓冲区大小
    // 生词本数据的字段分隔符，与客户端 WordVocabulary 约定的格式一致
    constexpr const char *VOCAB_FIELD_SEP = "|^|";
    // 生词本记录的字段数量：单词/释义/音标/例句/翻译/收藏标识
    constexpr int VOCAB_FIELD_COUNT = 6;

    // 按分隔符拆分字符串：空字段同样保留，保证各协议字段数稳定可预期
    std::vector<std::string> splitFields(const std::string &text, const std::string &sep)
    {
        std::vector<std::string> fields;
        size_t start = 0;
        while (true)
        {
            size_t pos = text.find(sep, start);
            if (pos == std::string::npos)
            {
                fields.push_back(text.substr(start));
                break;
            }
            fields.push_back(text.substr(start, pos - start));
            start = pos + sep.size();
        }
        return fields;
    }

    // 优雅关闭：信号处理器只能是无捕获的 C 函数，故用全局指针回指当前 Server 实例
    Server *g_signalTarget = nullptr;
    void onTerminationSignal(int /*sig*/)
    {
        if (g_signalTarget)
        {
            g_signalTarget->stop();
        }
    }
}

// 安全拷贝：确保目标缓冲区以 '\0' 结尾
// strncpy 在源串长度 >= n 时不会写入终止符，直接用会导致后续 strlen/strcmp 越界读取
void Server::safeStrcpy(char *dst, size_t dst_size, const char *src)
{
    if (!dst || dst_size == 0)
    {
        return;
    }
    if (!src)
    {
        dst[0] = '\0';
        return;
    }
    size_t len = strnlen(src, dst_size - 1);
    memcpy(dst, src, len);
    dst[len] = '\0';
}

// 安全拷贝（std::string 版本）：按最大长度截断
void Server::safeStrcpy(std::string &dst, const std::string &src, size_t max_len)
{
    dst = src.length() > max_len ? src.substr(0, max_len) : src;
}

// 服务器的构造函数：完成套接字创建，端口号快速重用，绑定IP地址和端口号
// 初始化列表顺序与 server.hpp 中的成员声明顺序保持一致，避免 -Wreorder 告警
Server::Server(DatabaseManager &db_manage, const shared_ptr<threadPool> thread_pool, const string ip, int port)
    : sfd_(-1), port_(port), ip_(ip), db_manager_(db_manage), thread_pool_(thread_pool)
{
    // 创建套接字
    this->sfd_ = socket(AF_INET, SOCK_STREAM, 0);
    HANDLE_INIT_ERROR(sfd_ < 0);
    // 端口号快速重用
    int opt = 1;
    HANDLE_INIT_ERROR(setsockopt(sfd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0);
    // if (setsockopt(sfd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0)
    // {
    //     close(sfd_);
    //     throw runtime_error("setsockopt error");
    // }
    // 绑定端口号，IP地址
    sockaddr_in sin;
    sin.sin_family = AF_INET;
    sin.sin_port = htons(port);
    sin.sin_addr.s_addr = inet_addr(ip.c_str());
    HANDLE_INIT_ERROR(bind(sfd_, (sockaddr *)&sin, sizeof(sin)) < 0);
    // if (bind(sfd_, (sockaddr *)&sin, sizeof(sin)) < 0)
    // {
    //     close(sfd_);
    //     throw runtime_error("bind error");
    // }
    // cerr << "bind success" << endl;
}
// 析构函数
Server::~Server()
{
    stop();
}

// ---- 协议版本管理 ----
// 版本在第一帧就确定，之后整条连接固定，因此这里只做增删查，不做切换。
void Server::setProtocolVersion(int cfd, int version)
{
    std::lock_guard<std::mutex> lock(version_mutex_);
    conn_version_[cfd] = version;
}

int Server::protocolVersion(int cfd) const
{
    std::lock_guard<std::mutex> lock(version_mutex_);
    auto it = conn_version_.find(cfd);
    // 未知（比如还没收过完整首帧就要回包）时按 v1 兜底，保证旧客户端行为不变
    return it == conn_version_.end() ? ProtocolFrame::kV1Fixed : it->second;
}

void Server::eraseProtocolVersion(int cfd)
{
    std::lock_guard<std::mutex> lock(version_mutex_);
    conn_version_.erase(cfd);
}

void Server::bindUser(int cfd, long long uid)
{
    std::lock_guard<std::mutex> lock(user_mutex_);
    conn_user_id_[cfd] = uid;
}

void Server::eraseUser(int cfd)
{
    std::lock_guard<std::mutex> lock(user_mutex_);
    conn_user_id_.erase(cfd);
}

bool Server::currentUserId(int cfd, long long &uid) const
{
    std::lock_guard<std::mutex> lock(user_mutex_);
    auto it = conn_user_id_.find(cfd);
    if (it == conn_user_id_.end())
    {
        return false;
    }
    uid = it->second;
    return true;
}

bool Server::resolveIdentity(int cfd, std::string &identityName)
{
    long long uid = 0;
    if (!currentUserId(cfd, uid))
    {
        return false;
    }
    return db_manager_.getNameById(uid, identityName);
}


// 统一发送出口。
// 约定：传入的 Msg 是主机字节序，序列化（含字节序转换）全部在这里做，
// 调用方不再各自 networkByteOrder()——那正是之前 v1/v2 混用会转两次的隐患。
//
// 此前每个响应函数各自 send 一次 sizeof(Msg)，历史/收藏列表还要手写
// EAGAIN 重试循环。这里一并收口：先序列化成字节串，再循环 send 到发完，
// 调用方只关心"发出去了没有"，不再重复处理短写。
bool Server::sendMsg(int cfd, const Msg &msg, int flags)
{
    std::string buf;
    if (protocolVersion(cfd) == ProtocolFrame::kV2Frame)
    {
        // v2：变长帧，name/text 按实际长度走，不再补 1280 字节的零
        buf = ProtocolFrame::encode(msg.type, std::string(msg.name), std::string(msg.text));
    }
    else
    {
        // v1：定长 1316 字节，type 需转网络字节序
        Msg net = msg;
        net.networkByteOrder();
        buf.assign(reinterpret_cast<const char *>(&net), sizeof(Msg));
    }

    size_t sent = 0;
    int retry = 0;
    while (sent < buf.size())
    {
        ssize_t n = send(cfd, buf.data() + sent, buf.size() - sent, flags);
        if (n < 0)
        {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                // 发送缓冲区满：退避重试。给足次数，避免慢客户端被直接判失败
                if (++retry > 1000)
                {
                    LOG(LogLevel::ERROR, "发送重试次数超限，放弃: " << strerror(errno));
                    return false;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                continue;
            }
            if (errno == EINTR)
                continue;
            LOG(LogLevel::ERROR, "发送失败: " << strerror(errno));
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}
void Server::installSignalHandlers()
{
    g_signalTarget = this;
    struct sigaction sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sa_handler = onTerminationSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    LOG(LogLevel::INFO, "Signal handlers installed (SIGINT/SIGTERM -> graceful shutdown)");
}

// 启动服务器
bool Server::start()
{
    // 添加 listen()
    if (listen(sfd_, 128) < 0)
    {
        LOG(LogLevel::ERROR, "listen error: " << strerror(errno));
        return false;
    }

    LOG(LogLevel::INFO, "Server listening on " << ip_ << ":" << port_);
    // 设置socket为非阻塞模式，避免accept阻塞
    int flags = fcntl(sfd_, F_GETFL, 0);
    fcntl(sfd_, F_SETFL, flags | O_NONBLOCK);

    runnning_ = true;

    // 安装优雅关闭信号处理器：Ctrl+C(SIGINT) / kill(SIGTERM) 时停止接收新连接，
    // 已建立的连接在途请求由工作线程自然处理完（recv 10s 超时后退出），不再粗暴杀进程。
    installSignalHandlers();

    while (runnning_)
    {
        sockaddr_in client_addr;
        socklen_t addr_len = sizeof(client_addr);
        int cfd = accept(sfd_, (sockaddr *)&client_addr, &addr_len);

        if (cfd < 0)
        {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                // 没有新连接，正常等待
                usleep(100000); // 100ms
                continue;
            }
            else if (errno == EINTR)
            {
                // 被信号中断，继续尝试
                continue;
            }
            else
            {
                LOG(LogLevel::ERROR, "accept error: " << strerror(errno));
                if (runnning_)
                    continue; // 严重错误也继续运行
            }
        }
        else
        {
            // 有新连接，正常处理
            handleNewConnection(cfd, client_addr);
        }
    }

    // 监听套接字可能已在 stop() 中关闭并置为 -1，此处需判空避免无效 close
    if (sfd_ >= 0)
    {
        close(sfd_);
        sfd_ = -1;
    }
    LOG(LogLevel::INFO, "Server stopped gracefully");
    return true;
}

void Server::handleNewConnection(int cfd, sockaddr_in client_addr)
{
    // 客户端 socket 使用阻塞模式 + 收发超时：
    // 既避免非阻塞 EAGAIN 空转占满 CPU，又能周期性醒来检查心跳超时
    struct timeval rcvTimeout {RECV_TIMEOUT_SEC, 0};
    struct timeval sndTimeout {RECV_TIMEOUT_SEC, 0};
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &rcvTimeout, sizeof(rcvTimeout));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &sndTimeout, sizeof(sndTimeout));

    // 使用try-catch确保异常不会影响服务器
    try
    {
        auto client_addr_copy = client_addr;
        thread_pool_->addTask([this, cfd, client_addr_copy]()
                              {
            try {
                handleClient(cfd, client_addr_copy);
            }
            catch (const std::exception& e) {
                LOG(LogLevel::ERROR, "处理客户端时发生异常: " << e.what());
            }
            close(cfd); // 连接 fd 统一在此关闭，handleClient 内不再 close
        });
    }
    catch (const std::exception &e)
    {
        LOG(LogLevel::ERROR, "添加任务到线程池失败: " << e.what());
        close(cfd);
    }
}
// 停止服务器
bool Server::stop()
{
    if (runnning_)
    {
        runnning_ = false;
        if (sfd_ >= 0)
        {
            // 关闭监听套接字
            close(sfd_);
            sfd_ = -1; // 设置为无效套接字
        }

        LOG(LogLevel::INFO, "Server stopped gracefully");
        return true;
    }
    return false;
}
// 处理客户端函数
void Server::handleClient(int cfd, sockaddr_in client_addr)
{
    std::string client_ip = inet_ntoa(client_addr.sin_addr);
    int client_port = ntohs(client_addr.sin_port);
    std::string username; // 记录当前连接的用户名

    LOG(LogLevel::INFO, "开始处理客户端 " << client_ip << ":" << client_port << " 的连接");

    // TCP 是字节流，recv 一次可能返回任意长度，必须先缓冲再按协议切包。
    // v1 按定长 sizeof(Msg) 切，v2 按帧头长度字段切——同一套缓冲支持两种版本。
    std::vector<char> readBuf;
    readBuf.reserve(sizeof(Msg) * 2);
    char chunk[RECV_CHUNK_SIZE];
    // 最近一次收到报文的时间，用于心跳超时判定
    auto lastActive = std::chrono::steady_clock::now();
    // 本连接的协议版本：首帧判定后固定，未知前为 kUnknown
    int version = ProtocolFrame::kUnknown;
    bool badFrame = false;

    while (runnning_ && !badFrame)
    {
        ssize_t recv_len = recv(cfd, chunk, sizeof(chunk), 0);

        if (recv_len < 0)
        {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                // 收超时：检查是否已长时间无任何报文（客户端崩溃/掉网且没有发 FIN）
                int64_t idleSec = std::chrono::duration_cast<std::chrono::seconds>(
                                      std::chrono::steady_clock::now() - lastActive)
                                      .count();
                if (idleSec >= HEARTBEAT_KICK_SEC)
                {
                    LOG(LogLevel::INFO, "心跳超时(" << idleSec << "s)，关闭连接: " << client_ip << ":" << client_port);
                    break;
                }
                continue;
            }
            if (errno == EINTR)
            {
                // 被信号中断，继续接收
                continue;
            }
            LOG(LogLevel::ERROR, "接收客户端 " << client_ip << ":" << client_port << " 数据错误: " << strerror(errno));
            break;
        }

        if (recv_len == 0)
        {
            // 客户端正常断开连接（收到 FIN）
            LOG(LogLevel::INFO, "客户端主动断开连接: " << client_ip << ":" << client_port);
            break;
        }

        // 收到数据，刷新活跃时间并追加到拼包缓冲
        lastActive = std::chrono::steady_clock::now();
        readBuf.insert(readBuf.end(), chunk, chunk + recv_len);

        // 按协议切出完整消息，不足一帧的字节留在缓冲中等待下次 recv
        for (;;)
        {
            // 版本未定：用前 4 字节判定。v2 是固定 magic，v1 是 type(1~11)，不会混淆。
            if (version == ProtocolFrame::kUnknown)
            {
                int v = ProtocolFrame::detectVersion(readBuf.data(), readBuf.size());
                if (v == ProtocolFrame::kUnknown)
                {
                    break; // 连 4 字节都不到，继续 recv
                }
                version = v;
                setProtocolVersion(cfd, v);
                LOG(LogLevel::INFO, "连接协议版本: " << (v == ProtocolFrame::kV2Frame ? "v2 变长帧" : "v1 定长"));
            }

            Msg msg;
            memset(&msg, 0, sizeof(msg));
            size_t frameLen = 0;

            if (version == ProtocolFrame::kV2Frame)
            {
                ProtocolFrame::Frame frame;
                ProtocolFrame::ParseResult r =
                    ProtocolFrame::parse(readBuf.data(), readBuf.size(), frame, frameLen);
                if (r == ProtocolFrame::ParseResult::NeedMore)
                {
                    break; // 半包，继续 recv
                }
                if (r == ProtocolFrame::ParseResult::Invalid)
                {
                    // 帧头非法（magic 错 / 长度越界 / bodyLen 与字段长度不符）。
                    // 此时缓冲里的字节边界已经不可信，只能断开，不能跳过继续解析。
                    LOG(LogLevel::ERROR, "v2 帧头非法，关闭连接: " << client_ip << ":" << client_port);
                    badFrame = true;
                    break;
                }
                msg.type = frame.type;
                // 落到定长 Msg 供既有处理链路复用；v2 的 name/text 可能比 v1 长，
                // 超出部分按 v1 字段宽度截断（用户名/单词实际远小于此）。
                safeStrcpy(msg.name, NAME_BUF_SIZE, frame.name.c_str());
                safeStrcpy(msg.text, TEXT_BUF_SIZE, frame.text.c_str());
            }
            else
            {
                if (readBuf.size() < sizeof(Msg))
                {
                    break;
                }
                memcpy(&msg, readBuf.data(), sizeof(Msg));
                msg.hostByteOrder();
                frameLen = sizeof(Msg);
            }

            readBuf.erase(readBuf.begin(), readBuf.begin() + frameLen);

            // 验证消息类型有效性（1~11，与客户端 protocol/message.h 的枚举保持一致）
            if (msg.type < 1 || msg.type > MAX_MSG_TYPE)
            {
                LOG(LogLevel::INFO, "收到无效消息类型: " << static_cast<int>(msg.type));
                continue; // 跳过无效消息，继续处理下一条
            }

            LOG(LogLevel::DEBUG, "收到客户端消息，类型: " << static_cast<int>(msg.type));
            // 在登录成功后记录用户名
            if (msg.type == L)
            {
                username = msg.name; // 记录登录的用户名
            }
            processMessage(cfd, msg, client_addr);
        }
    }

    // 版本表按连接存活，连接结束必须清理，否则 fd 复用后会读到旧版本
    eraseProtocolVersion(cfd);
    // 身份映射随连接一并清理，避免 fd 复用后串到上一个用户
    eraseUser(cfd);

    // 连接关闭兜底：已登录用户置为离线，避免残留在线状态
    if (!username.empty())
    {
        const char *result = db_manager_.logoutUser(username);
        LOG(LogLevel::INFO, "更新用户状态结果: " << username << " " << result);
    }
    // fd 由 handleNewConnection 投递任务的 lambda 统一 close，这里不再重复关闭
    LOG(LogLevel::INFO, "客户端连接处理结束: " << client_ip << ":" << client_port);
}

void Server::processMessage(int cfd, Msg &msg, sockaddr_in client_addr)
{
    std::string client_ip = inet_ntoa(client_addr.sin_addr);

    LOG(LogLevel::DEBUG, "收到消息，类型: " << static_cast<int>(msg.type)
                       << " 用户名: " << msg.name);

    switch (msg.type)
    {
    case R: // 注册
        responseRegister(cfd, msg);
        break;
    case L: // 登录
        responseLogin(cfd, msg);
        break;
    case Q: // 退出
        responseQuit(cfd, msg);
        break;
    case S: // 查询
        responseQuery(cfd, msg);
        break;
    case H: // 历史记录
        responseHistory(cfd, msg);
        break;
    case A: // 心跳检测：收到客户端心跳，立即回 ACK
        responseHeartbeat(cfd, msg, client_addr);
        break;
    case C: // 收藏单词
        responseCollect(cfd, msg);
        break;
    case D: // 收藏记录
        responseCollectRecord(cfd, msg);
        break;
    case U: // 注销账号：删除用户及其历史/收藏/生词本数据
        responseUnregister(cfd, msg);
        break;
    case V: // 生词本增删
        responseVocabulary(cfd, msg);
        break;
    case W: // 生词本记录列表
        responseVocabularyList(cfd, msg);
        break;
    default:
        // 这里应该不会执行，因为前面已经验证了消息类型
        LOG(LogLevel::ERROR, "未处理的消息类型: " << static_cast<int>(msg.type));
        break;
    }
}

// 提供一个获取当前系统时间的函数
string Server::getCurrentTime()
{
    // 保存查找单词的记录
    /*
    获取当前系统时间对应的参数，将以秒为单位的时间转变为时间的结构体
    保存当前系统时间的字符串中，将结构体中的年月日时分秒转变成格式串
    */
    time_t now = time(NULL);
    tm local;
    // 服务端是多线程环境，使用 localtime_r 避免共享静态缓冲区产生竞态
    localtime_r(&now, &local);
    char time_str[20] = "";
    strftime(time_str, sizeof(time_str), "%Y-%m-%d %H:%M:%S", &local);
    return string(time_str);
}

// 响应客户端心跳检测请求函数
void Server::responseHeartbeat(int cfd, Msg &msg, sockaddr_in client_addr)
{
    // 心跳报文不携带业务数据，此处仅需回送 ALIVE
    (void)msg;
    std::string client_ip = inet_ntoa(client_addr.sin_addr);

    Msg heartbeatResp;
    memset(&heartbeatResp, 0, sizeof(heartbeatResp));
    heartbeatResp.type = A;
    safeStrcpy(heartbeatResp.text, TEXT_BUF_SIZE, "ALIVE");

    if (!sendMsg(cfd, heartbeatResp, 0))
    {
        // 发送失败，可能是连接已关闭
        LOG(LogLevel::DEBUG, "发送心跳响应失败，连接可能已关闭: " << client_ip);
        return; // 不抛出异常，由调用者处理连接状态
    }
    else
    {
        LOG(LogLevel::DEBUG, "心跳响应已发送: " << client_ip);
    }
}

// 响应客户端注册请求函数
void Server::responseRegister(int cfd, Msg &msg)
{
    LOG(LogLevel::INFO, msg.name << " :Entering Register");
    // 执行注册操作
    // 用success存储返回结果，如果注册成功回复OK，否则返回EXISTS
    Msg response;
    memset(&response, 0, sizeof(response));
    response.type = R;
    safeStrcpy(response.name, NAME_BUF_SIZE, msg.name);
    // 注册结果通过出参回传新用户的稳定标识与角色。
    // 协议格式与客户端 UserSession::processRegisterResponse 约定：
    //   成功：SUCCESS:<用户名>:<密码>:<用户ID>:<角色>
    //   失败：ERROR:<失败原因>
    long long userId = 0;
    int role = 0;
    int success = db_manager_.registerUser(msg.name, msg.text, &userId, &role);
    if (success)
    {
        // 精度限定符为各字段设定上限，保证拼接结果必然小于 TEXT_BUF_SIZE：
        // 8(SUCCESS:) + 31(用户名) + 1 + 1000(密码) + 1 + 19(用户ID) + 1 + 10(角色) < 1280
        snprintf(response.text, TEXT_BUF_SIZE, "SUCCESS:%.31s:%.1000s:%lld:%d",
                 msg.name, msg.text, userId, role);
        LOG(LogLevel::INFO, "Register attempt: " << msg.name << " - SUCCESS, userId=" << userId);
    }
    else
    {
        safeStrcpy(response.text, TEXT_BUF_SIZE, "ERROR:用户名已存在或注册失败");
        LOG(LogLevel::INFO, "Register attempt: " << msg.name << " - FAILED");
    }
    // 发送请求
    // 转变为网络字节序

    if (!sendMsg(cfd, response, 0))
    {
        LOG(LogLevel::ERROR, "注册的结果发送失败" << strerror(errno));
        return;
    }
}
// 响应客户端登录请求函数
void Server::responseLogin(int cfd, Msg &msg)
{
    LOG(LogLevel::INFO, msg.name << " :Entering Login");

    Msg response;
    memset(&response, 0, sizeof(response));
    response.type = L;
    safeStrcpy(response.name, NAME_BUF_SIZE, msg.name);
    bool is_online = false;
    long long userId = 0;
    int role = 0;

    // 执行登录函数，成功时回传用户标识与角色
    int loginResult = db_manager_.loginUser(msg.name, msg.text, is_online, &userId, &role);

    // 添加详细的调试信息
    LOG(LogLevel::INFO, "Login result - code: " << loginResult << ", is_online: " << is_online);

    // 根据登录结果设置响应文本。
    // 协议格式与客户端 UserSession::processLoginResponse 约定：
    //   成功：SUCCESS:<用户名>:<密码>:<用户ID>:<角色>
    //   失败：ERROR:<失败原因>
    switch (loginResult)
    {
    case 0: // 登录成功
        if (is_online)
        {
            safeStrcpy(response.text, TEXT_BUF_SIZE, "ERROR:用户已在线");
        }
        else
        {
            // 精度限定符为各字段设定上限，保证拼接结果必然小于 TEXT_BUF_SIZE（同上）
            snprintf(response.text, TEXT_BUF_SIZE, "SUCCESS:%.31s:%.1000s:%lld:%d",
                     msg.name, msg.text, userId, role);
            // 登录成功：把用户标识绑定到本连接，后续业务请求只认这个身份
            bindUser(cfd, userId);
        }
        break;
    case 1: // 用户不存在
        safeStrcpy(response.text, TEXT_BUF_SIZE, "ERROR:用户不存在");
        break;
    case 2: // 密码错误
        safeStrcpy(response.text, TEXT_BUF_SIZE, "ERROR:密码错误");
        break;
    default: // 其他错误
        safeStrcpy(response.text, TEXT_BUF_SIZE, "ERROR:登录失败");
        break;
    }

    // 发送请求

    if (!sendMsg(cfd, response, 0))
    {
        LOG(LogLevel::ERROR, "登录的结果发送失败" << strerror(errno));
        return;
    }
}
// 响应客户端查询请求函数
void Server::responseQuery(int cfd, Msg &msg)
{
    std::string identity;
    if (!resolveIdentity(cfd, identity))
    {
        Msg response;
        memset(&response, 0, sizeof(response));
        response.type = S;
        safeStrcpy(response.name, NAME_BUF_SIZE, msg.name);
        safeStrcpy(response.text, TEXT_BUF_SIZE, "**ERROR**");
        sendMsg(cfd, response, 0);
        return;
    }
    LOG(LogLevel::INFO, msg.name << " :Entering Query ");
    // 执行查询操作
    LOG(LogLevel::INFO, "Query word : " << msg.text);
    WordEntry entry;
    Msg response;
    memset(&response, 0, sizeof(response));
    response.type = S;
    safeStrcpy(response.name, NAME_BUF_SIZE, msg.name);

    int collectFlag = 0;
    int vocabFlag = 0;
    // 每 5000 次查询输出一次热点词缓存命中率，供压测/线上观测（频率低，不影响主链路）
    static atomic<size_t> query_counter{0};
    if (++query_counter % 5000 == 0)
    {
        WordCache &cache = WordCache::getInstance();
        LOG(LogLevel::INFO,
            "cache stat: hit=" << cache.hitCount() << " miss=" << cache.missCount()
                               << " size=" << cache.size() << "/" << cache.capacity()
                               << " rate=" << std::fixed << std::setprecision(2)
                               << cache.hitRate() * 100.0 << "%");
    }
    bool found = db_manager_.querryWord(identity, msg.text, entry, &collectFlag, &vocabFlag);
    if (found)
    {
        // 响应格式与客户端 WordSearch::processSearchResponse 约定：
        // 单词|^|释义|^|音标|^|例句|^|翻译|^|收藏标志|^|生词本标志
        // dict 表已随词典升级补齐音标/例句/例句翻译，这里按词条真实字段拼装，
        // 不再像旧版那样把三列留空。
        // 拼接后用 safeStrcpy 受控拷贝，避免 snprintf 变参截断告警。
        string payload = string(msg.text) + VOCAB_FIELD_SEP + entry.mean +
                         VOCAB_FIELD_SEP + entry.phonetic + VOCAB_FIELD_SEP +
                         entry.example + VOCAB_FIELD_SEP + entry.translation +
                         VOCAB_FIELD_SEP + std::to_string(collectFlag) + VOCAB_FIELD_SEP +
                         std::to_string(vocabFlag);
        safeStrcpy(response.text, TEXT_BUF_SIZE, payload.c_str());
        LOG(LogLevel::INFO, "单词查询回包内容：" << response.text);
    }
    else
    {
        // 客户端按精确字符串 "NOT_FOUND" 判定单词不存在
        safeStrcpy(response.text, TEXT_BUF_SIZE, "NOT_FOUND");
    }
    // 发送请求
    // 转变为网络字节序

    if (!sendMsg(cfd, response, 0))
    {
        LOG(LogLevel::ERROR, "单词查询的结果发送失败" << strerror(errno));
        return;
    }
    // 保存查找单词的记录：只记查得到的词。
    // 查不到的词记进去只会得到一条空释义的历史，既污染列表也没意义。
    // 历史表沿用"单词 + 释义"两列，不重复存例句：历史列表展示的是查过什么词，
    // 需要完整词条时客户端会重新发起查词。
    if (found)
    {
        const string time_str = getCurrentTime();
        db_manager_.recordHistory(identity, msg.text, entry.mean, time_str);
    }
}
// 响应客户端历史记录请求函数
void Server::responseHistory(int cfd, Msg &msg)
{
    std::string identity;
    if (!resolveIdentity(cfd, identity))
    {
        Msg response;
        memset(&response, 0, sizeof(response));
        response.type = H;
        safeStrcpy(response.name, NAME_BUF_SIZE, msg.name);
        safeStrcpy(response.text, TEXT_BUF_SIZE, "**ERROR**");
        sendMsg(cfd, response, 0);
        return;
    }
    LOG(LogLevel::INFO, msg.name << " :Entering History");

    // 获取历史记录列表
    std::vector<std::string> historyRecords;
    if (!db_manager_.getHistory(identity, historyRecords))
    {
        // 发送错误标志
        Msg errorMsg;
        memset(&errorMsg, 0, sizeof(errorMsg));
        errorMsg.type = H;
        safeStrcpy(errorMsg.name, NAME_BUF_SIZE, msg.name);
        safeStrcpy(errorMsg.text, TEXT_BUF_SIZE, "**ERROR**");
        sendMsg(cfd, errorMsg, 0);
        return;
    }

    if (historyRecords.empty())
    {
        // 发送空记录标志
        Msg emptyMsg;
        memset(&emptyMsg, 0, sizeof(emptyMsg));
        emptyMsg.type = H;
        safeStrcpy(emptyMsg.name, NAME_BUF_SIZE, msg.name);
        safeStrcpy(emptyMsg.text, TEXT_BUF_SIZE, "**EMPTY**");
        sendMsg(cfd, emptyMsg, 0);
    }
    else
    {
        // 逐条发送历史记录
        for (size_t i=0;i<historyRecords.size();i++)
        {
            Msg response;
            memset(&response, 0, sizeof(response));
            response.type = H;
            safeStrcpy(response.name, NAME_BUF_SIZE, msg.name);
            safeStrcpy(response.text, TEXT_BUF_SIZE, historyRecords[i].c_str());

            // 短写与 EAGAIN 重试已在 sendMsg 内部处理，这里只判断成败
            if (!sendMsg(cfd, response, MSG_DONTWAIT))
            {
                LOG(LogLevel::ERROR,"发送历史记录失败");

                //尝试发送错误通知客户端
                Msg errorMsg;
                memset(&errorMsg,0,sizeof(errorMsg));
                errorMsg.type=H;
                safeStrcpy(errorMsg.name, NAME_BUF_SIZE, msg.name);
                safeStrcpy(errorMsg.text, TEXT_BUF_SIZE, "**ERROR**");
                sendMsg(cfd, errorMsg, MSG_DONTWAIT);
                return;
            }
            //每次发送10条记录添加一个小延迟，避免淹没接收端
            if((i+1)%10==0){
                std::this_thread::sleep_for(std::chrono::microseconds(1));
            }
            LOG(LogLevel::DEBUG,"已发送历史记录"<<(i+1)<<"/"<<historyRecords.size());
        }
    }

    // 确保发送结束标志
    Msg overMsg;
    memset(&overMsg, 0, sizeof(overMsg));
    overMsg.type = H;
    safeStrcpy(overMsg.name, NAME_BUF_SIZE, msg.name);
    safeStrcpy(overMsg.text, TEXT_BUF_SIZE, "**OVER**");

    if (!sendMsg(cfd, overMsg, MSG_DONTWAIT)) {
        LOG(LogLevel::ERROR, "发送历史记录结束标志失败");
    } else {
        LOG(LogLevel::INFO, "历史记录发送完成，共发送 " << historyRecords.size() << " 条记录");
    }
}
// 响应客户端退出请求函数
void Server::responseQuit(int cfd, Msg &msg)
{
    LOG(LogLevel::INFO, msg.name << " :Entering Quit");

    Msg response;
    memset(&response, 0, sizeof(response));
    response.type = Q; // 退出响应类型
    safeStrcpy(response.name, NAME_BUF_SIZE, msg.name);

    // 退出身份以连接绑定为准；未绑定时兜底用报文名（兼容未登录退出）
    std::string identity = msg.name;
    long long quitUid = 0;
    if (currentUserId(cfd, quitUid))
    {
        std::string boundName;
        if (db_manager_.getNameById(quitUid, boundName))
        {
            identity = boundName;
        }
    }

    // 执行退出操作
    const char *result = db_manager_.logoutUser(identity);
    LOG(LogLevel::DEBUG, "退出登录结果: " << result);
    if (strcmp(result, "user not online") == 0)
    {
        LOG(LogLevel::INFO, msg.name << ":" << "已经下线");
        return;
    }

    if (strcmp(result, "user offline success") == 0)
    {
        // 协议格式与客户端 UserSession::processLogoutResponse 约定：SUCCESS 前缀
        snprintf(response.text, sizeof(response.text), "SUCCESS:%s", identity.c_str());
        eraseUser(cfd);
        LOG(LogLevel::INFO, "用户退出成功: " << identity);
    }
    else if (strcmp(result, "user offline fail") == 0)
    {
        safeStrcpy(response.text, TEXT_BUF_SIZE, "ERROR:退出失败");
        LOG(LogLevel::INFO, "用户退出失败: " << msg.name);
    }
    else
    {
        LOG(LogLevel::ERROR, "用户退出失败: " << msg.name << " 原因: " << result);
    }


    if (!sendMsg(cfd, response, 0))
    {
        LOG(LogLevel::ERROR, "发送退出结果失败: " << strerror(errno));
    }
    LOG(LogLevel::INFO, msg.name << " :Logout completed");
}

// 响应客户端收藏请求函数
void Server::responseCollect(int cfd, Msg &msg)
{
    std::string identity;
    if (!resolveIdentity(cfd, identity))
    {
        Msg response;
        memset(&response, 0, sizeof(response));
        response.type = C;
        safeStrcpy(response.name, NAME_BUF_SIZE, msg.name);
        safeStrcpy(response.text, TEXT_BUF_SIZE, "**ERROR**");
        sendMsg(cfd, response, 0);
        return;
    }
    LOG(LogLevel::INFO, " 收藏单词: " << msg.name << " " << msg.text);
    Msg response;
    memset(&response, 0, sizeof(response));
    response.type = C;
    // 解析请求文本：6 个字段，缺一视为格式错误
    // 请求格式与客户端 WordCollect::collectWord 约定：
    // 单词|^|释义|^|音标|^|例句|^|翻译|^|当前收藏状态
    std::vector<std::string> fields = splitFields(std::string(msg.text), VOCAB_FIELD_SEP);
    if (fields.size() < 6)
    {
        LOG(LogLevel::ERROR, "收藏请求格式错误，字段数: " << fields.size());
        safeStrcpy(response.text, TEXT_BUF_SIZE, "format is incorrect");
        if (!sendMsg(cfd, response, 0))
        {
            LOG(LogLevel::ERROR, "发送错误响应失败");
        }
        return;
    }

    const std::string &word = fields[0];
    const std::string &meaning = fields[1];
    const std::string &phonetic = fields[2];
    const std::string &example = fields[3];
    const std::string &translation = fields[4];

    // 收藏采用 toggle 语义：已收藏则取消，未收藏则插入
    const char *result = db_manager_.collectWord(identity, word, meaning, phonetic, example, translation);
    LOG(LogLevel::DEBUG, "收藏操作结果: " << result);
    if (strcmp(result, "already collected") == 0)
    {
        // 已经收藏,进行取消收藏
        result = db_manager_.cancelCollectWord(identity, word);
        if (strcmp(result, "delete success") == 0)
        {
            LOG(LogLevel::INFO, "取消收藏成功");
            safeStrcpy(response.text, TEXT_BUF_SIZE,
                       ("cancel_success" + std::string(VOCAB_FIELD_SEP) + word).c_str());
        }
        else
        {
            LOG(LogLevel::ERROR, "取消收藏失败");
            safeStrcpy(response.text, TEXT_BUF_SIZE, "cancel_error");
        }
    }
    else if (strcmp(result, "success") == 0)
    {
        LOG(LogLevel::INFO, "收藏成功");
        safeStrcpy(response.text, TEXT_BUF_SIZE,
                   ("collect_success" + std::string(VOCAB_FIELD_SEP) + word).c_str());
    }
    else
    {
        LOG(LogLevel::ERROR, "收藏功能出现未知错误");
        safeStrcpy(response.text, TEXT_BUF_SIZE, "collect_error");
    }
    if (!sendMsg(cfd, response, 0))
    {
        LOG(LogLevel::ERROR, "发送错误响应失败");
    }
    return;
}

void Server::responseCollectRecord(int cfd, Msg &msg)
{
    std::string identity;
    if (!resolveIdentity(cfd, identity))
    {
        Msg response;
        memset(&response, 0, sizeof(response));
        response.type = D;
        safeStrcpy(response.name, NAME_BUF_SIZE, msg.name);
        safeStrcpy(response.text, TEXT_BUF_SIZE, "**ERROR**");
        sendMsg(cfd, response, 0);
        return;
    }
    LOG(LogLevel::INFO, msg.name << " :Entering CollectRecord");

    // 获取历史记录列表
    std::vector<std::string> collectRecords;
    if (!db_manager_.getCollectWords(identity, collectRecords))
    {
        // 发送错误标志
        Msg errorMsg;
        memset(&errorMsg, 0, sizeof(errorMsg));
        errorMsg.type = D;
        safeStrcpy(errorMsg.name, NAME_BUF_SIZE, msg.name);
        safeStrcpy(errorMsg.text, TEXT_BUF_SIZE, "**ERROR**");
        sendMsg(cfd, errorMsg, 0);
        return;
    }

    if (collectRecords.empty())
    {
        // 发送空记录标志
        Msg emptyMsg;
        memset(&emptyMsg, 0, sizeof(emptyMsg));
        emptyMsg.type = D;
        safeStrcpy(emptyMsg.name, NAME_BUF_SIZE, msg.name);
        safeStrcpy(emptyMsg.text, TEXT_BUF_SIZE, "**EMPTY**");
        sendMsg(cfd, emptyMsg, 0);
    }
    else
    {
        // 逐条发送历史记录
        for (const auto &record : collectRecords)
        {
            Msg response;
            memset(&response, 0, sizeof(response));
            response.type = D;
            safeStrcpy(response.name, NAME_BUF_SIZE, msg.name);
            safeStrcpy(response.text, TEXT_BUF_SIZE, record.c_str());

            if (!sendMsg(cfd, response, 0))
            {
                LOG(LogLevel::ERROR, "发送收藏记录失败");
                return;
            }
        }
    }

    // 确保发送结束标志
    Msg overMsg;
    memset(&overMsg, 0, sizeof(overMsg));
    overMsg.type = D;
    safeStrcpy(overMsg.name, NAME_BUF_SIZE, msg.name);
    safeStrcpy(overMsg.text, TEXT_BUF_SIZE, "**OVER**");

    if (!sendMsg(cfd, overMsg, 0))
    {
        LOG(LogLevel::ERROR, "发送收藏记录结束标志失败");
    }
}

// ============================================================================
// 账号注销
// ============================================================================

// 响应客户端注销账号请求：校验密码后删除用户及其关联数据
void Server::responseUnregister(int cfd, Msg &msg)
{
    LOG(LogLevel::INFO, msg.name << " :Entering Unregister");

    Msg response;
    memset(&response, 0, sizeof(response));
    response.type = U;
    safeStrcpy(response.name, NAME_BUF_SIZE, msg.name);

    // 密码在 msg.text 中，与注册/登录保持一致的传参约定。
    // 删除前取出用户标识，注销成功后回传给客户端用于清理本地数据。
    // 协议格式与客户端 UserSession::processUnregisterResponse 约定：
    //   成功：SUCCESS:<用户名>:<用户ID>
    //   失败：ERROR:<失败原因>
    // 注销必须是本连接登录态：身份取绑定 uid，不再信任报文 name
    std::string identity;
    if (!resolveIdentity(cfd, identity))
    {
        safeStrcpy(response.text, TEXT_BUF_SIZE, "ERROR:未登录");
        sendMsg(cfd, response, 0);
        return;
    }

    long long userId = 0;
    const char *result = db_manager_.unregisterUser(identity, std::string(msg.text), &userId);

    if (strcmp(result, "unregister success") == 0)
    {
        snprintf(response.text, TEXT_BUF_SIZE, "SUCCESS:%s:%lld", identity.c_str(), userId);
        eraseUser(cfd);
        LOG(LogLevel::INFO, "用户注销成功: " << identity << ", userId=" << userId);
    }
    else if (strcmp(result, "user not found") == 0)
    {
        safeStrcpy(response.text, TEXT_BUF_SIZE, "ERROR:用户不存在");
        LOG(LogLevel::INFO, "注销失败，用户不存在: " << msg.name);
    }
    else if (strcmp(result, "password error") == 0)
    {
        safeStrcpy(response.text, TEXT_BUF_SIZE, "ERROR:密码错误");
        LOG(LogLevel::INFO, "注销失败，密码错误: " << msg.name);
    }
    else
    {
        safeStrcpy(response.text, TEXT_BUF_SIZE, "ERROR:注销失败");
        LOG(LogLevel::ERROR, "用户注销失败: " << msg.name << " 原因: " << result);
    }

    if (!sendMsg(cfd, response, 0))
    {
        LOG(LogLevel::ERROR, "发送注销结果失败" << strerror(errno));
    }
}

// ============================================================================
// 生词本
// ============================================================================

/*
响应客户端生词本增删请求
客户端请求 text 格式：单词|^|释义|^|音标|^|例句|^|翻译|^|当前状态(1加入/0移出)
响应 text 格式：状态码|^|单词，其中状态码取值
  add_success / add_error / remove_success / remove_error / format is incorrect
与客户端 WordVocabulary::processVocabularyResponse 的解析保持一致
*/
void Server::responseVocabulary(int cfd, Msg &msg)
{
    std::string identity;
    if (!resolveIdentity(cfd, identity))
    {
        Msg response;
        memset(&response, 0, sizeof(response));
        response.type = V;
        safeStrcpy(response.name, NAME_BUF_SIZE, msg.name);
        safeStrcpy(response.text, TEXT_BUF_SIZE, "**ERROR**");
        sendMsg(cfd, response, 0);
        return;
    }
    LOG(LogLevel::INFO, " 生词本操作: " << msg.name << " " << msg.text);

    Msg response;
    memset(&response, 0, sizeof(response));
    response.type = V;
    safeStrcpy(response.name, NAME_BUF_SIZE, msg.name);

    // 按 |^| 分割请求字段：单词/释义/音标/例句/翻译/状态
    string requestText = std::string(msg.text);
    vector<string> fields;
    size_t start = 0;
    size_t sepLen = strlen(VOCAB_FIELD_SEP);
    while (true)
    {
        size_t pos = requestText.find(VOCAB_FIELD_SEP, start);
        if (pos == string::npos)
        {
            fields.push_back(requestText.substr(start));
            break;
        }
        fields.push_back(requestText.substr(start, pos - start));
        start = pos + sepLen;
    }

    // 字段数不足，无法解析出单词与状态，直接返回格式错误
    if (fields.size() < static_cast<size_t>(VOCAB_FIELD_COUNT))
    {
        safeStrcpy(response.text, TEXT_BUF_SIZE, "format is incorrect");
        if (!sendMsg(cfd, response, 0))
        {
            LOG(LogLevel::ERROR, "发送生词本格式错误响应失败");
        }
        return;
    }

    const string &word = fields[0];
    const string &meaning = fields[1];
    const string &phonetic = fields[2];
    const string &example = fields[3];
    const string &translation = fields[4];
    // 状态字段为 "1" 表示当前在生词本中，需要移出；"0" 表示需要加入
    bool isAdd = (fields[5] != "1");

    const char *result = db_manager_.updateVocabulary(identity, word,
                                                      meaning, phonetic, example, translation,
                                                      isAdd);

    string status;
    if (strcmp(result, "add success") == 0)
    {
        status = "add_success";
    }
    else if (strcmp(result, "already exists") == 0)
    {
        // 已在生词本中，视为加入成功（幂等）
        status = "add_success";
    }
    else if (strcmp(result, "remove success") == 0)
    {
        status = "remove_success";
    }
    else if (strcmp(result, "not exists") == 0)
    {
        // 本就不在生词本中，视为移出成功（幂等）
        status = "remove_success";
    }
    else
    {
        status = isAdd ? "add_error" : "remove_error";
        LOG(LogLevel::ERROR, "生词本操作失败: " << msg.name << " " << result);
    }

    // 响应格式：状态码|^|单词
    snprintf(response.text, sizeof(response.text), "%s%s%s", status.c_str(), VOCAB_FIELD_SEP, word.c_str());

    if (!sendMsg(cfd, response, 0))
    {
        LOG(LogLevel::ERROR, "发送生词本操作结果失败" << strerror(errno));
    }
}

// 响应客户端生词本列表请求：逐条下发记录，以 **OVER** 标志收尾
void Server::responseVocabularyList(int cfd, Msg &msg)
{
    std::string identity;
    if (!resolveIdentity(cfd, identity))
    {
        Msg response;
        memset(&response, 0, sizeof(response));
        response.type = W;
        safeStrcpy(response.name, NAME_BUF_SIZE, msg.name);
        safeStrcpy(response.text, TEXT_BUF_SIZE, "**ERROR**");
        sendMsg(cfd, response, 0);
        return;
    }
    LOG(LogLevel::INFO, msg.name << " :Entering VocabularyList");

    vector<string> vocabularyRecords;
    if (!db_manager_.getVocabularyWords(identity, vocabularyRecords))
    {
        // 查询失败，发送错误标志
        Msg errorMsg;
        memset(&errorMsg, 0, sizeof(errorMsg));
        errorMsg.type = W;
        safeStrcpy(errorMsg.name, NAME_BUF_SIZE, msg.name);
        safeStrcpy(errorMsg.text, TEXT_BUF_SIZE, "**ERROR**");
        sendMsg(cfd, errorMsg, 0);
        return;
    }

    if (vocabularyRecords.empty())
    {
        // 空记录标志
        Msg emptyMsg;
        memset(&emptyMsg, 0, sizeof(emptyMsg));
        emptyMsg.type = W;
        safeStrcpy(emptyMsg.name, NAME_BUF_SIZE, msg.name);
        safeStrcpy(emptyMsg.text, TEXT_BUF_SIZE, "**EMPTY**");
        sendMsg(cfd, emptyMsg, 0);
        return;
    }

    // 逐条发送生词本记录，处理部分写
    for (size_t i = 0; i < vocabularyRecords.size(); i++)
    {
        Msg response;
        memset(&response, 0, sizeof(response));
        response.type = W;
        safeStrcpy(response.name, NAME_BUF_SIZE, msg.name);
        safeStrcpy(response.text, TEXT_BUF_SIZE, vocabularyRecords[i].c_str());

        // 短写与 EAGAIN 重试已在 sendMsg 内部处理，这里只判断成败
        if (!sendMsg(cfd, response, MSG_DONTWAIT))
        {
            LOG(LogLevel::ERROR, "发送生词本记录失败");
            return;
        }
        LOG(LogLevel::DEBUG, "已发送生词本记录" << (i + 1) << "/" << vocabularyRecords.size());
    }

    // 确保发送结束标志
    Msg overMsg;
    memset(&overMsg, 0, sizeof(overMsg));
    overMsg.type = W;
    safeStrcpy(overMsg.name, NAME_BUF_SIZE, msg.name);
    safeStrcpy(overMsg.text, TEXT_BUF_SIZE, "**OVER**");

    if (!sendMsg(cfd, overMsg, 0))
    {
        LOG(LogLevel::ERROR, "发送生词本记录结束标志失败");
    }
    else
    {
        LOG(LogLevel::INFO, "生词本记录发送完成，共发送 " << vocabularyRecords.size() << " 条记录");
    }
}