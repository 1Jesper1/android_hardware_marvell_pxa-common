/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Linux HCI_CHANNEL_USER Bluetooth HAL service for Marvell PXA988 (btmrvl_sdio hci0).
 */

#define LOG_TAG "android.hardware.bluetooth@1.0-service.pxa988"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <atomic>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include <android-base/properties.h>
#include <android/hardware/bluetooth/1.0/IBluetoothHci.h>
#include <android/hardware/bluetooth/1.0/IBluetoothHciCallbacks.h>
#include <hidl/HidlTransportSupport.h>
#include <log/log.h>

#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#ifndef BTPROTO_HCI
#define BTPROTO_HCI 1
#endif
#ifndef HCI_CHANNEL_USER
#define HCI_CHANNEL_USER 1
#endif
#ifndef HCIDEVDOWN
#define HCIDEVDOWN _IOW('H', 202, int)
#endif

struct sockaddr_hci {
    sa_family_t hci_family;
    unsigned short hci_dev;
    unsigned short hci_channel;
};

namespace {

/*
 * LE emulation. The SD8787 is a BR/EDR (BT 3.0) controller without LE, but the Android 13
 * stack sends LE commands unconditionally at start-up and asserts on their error status.
 * Answer the LE commands that complete with Command Complete here: success, zeroed return
 * parameters (LE Rand: random bytes). The stack then sees LE with no features, no buffers
 * and empty lists; the LMP feature bits still say "no LE". Other LE commands (Command Status
 * ones such as LE Create Connection) still go to the chip and fail there.
 */
/* The SM-T110 (goyawifi) has an SD8777 with real LE: no emulation there. */
static const bool kEmulateLe =
        android::base::GetProperty("ro.product.vendor.device", "") != "goyawifi";

static int le_return_len(uint16_t ocf) {
    switch (ocf) {
        case 0x001: case 0x005: case 0x006: case 0x008: case 0x009: case 0x00A: case 0x00B:
        case 0x00C: case 0x00E: case 0x010: case 0x011: case 0x012: case 0x014: case 0x024:
        case 0x027: case 0x028: case 0x029: case 0x02D: case 0x02E: case 0x031: case 0x04E:
        case 0x074:
            return 0;
        case 0x007: case 0x00F: case 0x02A: return 1;   /* adv tx power, FAL size, RL size */
        case 0x022: case 0x04B: return 2;               /* set data length, read tx power */
        case 0x002: return 3;                           /* read buffer size v1 */
        case 0x023: return 4;                           /* read suggested default data length */
        case 0x060: return 6;                           /* read buffer size v2 */
        case 0x003: case 0x01C: case 0x018: case 0x02F: return 8; /* features, states, rand, max len */
        case 0x017: return 16;                          /* encrypt */
        default: return -1;
    }
}

using android::sp;
using android::hardware::Return;
using android::hardware::Void;
using android::hardware::hidl_vec;
using android::hardware::bluetooth::V1_0::IBluetoothHci;
using android::hardware::bluetooth::V1_0::IBluetoothHciCallbacks;
using android::hardware::bluetooth::V1_0::Status;

constexpr uint8_t H4_TYPE_COMMAND = 0x01;
constexpr uint8_t H4_TYPE_ACL = 0x02;
constexpr uint8_t H4_TYPE_SCO = 0x03;
constexpr uint8_t H4_TYPE_EVENT = 0x04;
constexpr uint16_t HCI_DEV_ID = 0;

void unblock_bluetooth_rfkill() {
    DIR* dir = opendir("/sys/class/rfkill");
    if (!dir) {
        return;
    }
    struct dirent* ent;
    while ((ent = readdir(dir)) != nullptr) {
        if (ent->d_name[0] == '.') {
            continue;
        }
        char type_path[128];
        snprintf(type_path, sizeof(type_path), "/sys/class/rfkill/%s/type", ent->d_name);
        int tfd = open(type_path, O_RDONLY | O_CLOEXEC);
        if (tfd < 0) {
            continue;
        }
        char buf[32] = {};
        ssize_t n = read(tfd, buf, sizeof(buf) - 1);
        close(tfd);
        if (n > 0 && strncmp(buf, "bluetooth", 9) == 0) {
            char state_path[128];
            snprintf(state_path, sizeof(state_path), "/sys/class/rfkill/%s/state", ent->d_name);
            int sfd = open(state_path, O_WRONLY | O_CLOEXEC);
            if (sfd >= 0) {
                if (write(sfd, "1", 1) < 0) {
                    ALOGW("Failed to unblock %s: %s", state_path, strerror(errno));
                }
                close(sfd);
            }
        }
    }
    closedir(dir);
}

class PxaBluetoothHci : public IBluetoothHci {
public:
    Return<void> initialize(const sp<IBluetoothHciCallbacks>& cb) override {
        std::lock_guard<std::mutex> lock(lock_);
        close_locked();

        if (!cb) {
            return Void();
        }
        cb_ = cb;
        unblock_bluetooth_rfkill();

        int fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
        if (fd < 0) {
            ALOGE("socket(AF_BLUETOOTH, BTPROTO_HCI) failed: %s", strerror(errno));
            cb_->initializationComplete(Status::INITIALIZATION_ERROR);
            return Void();
        }

        /* Bring hci0 down so HCI_CHANNEL_USER exclusive bind succeeds */
        if (ioctl(fd, HCIDEVDOWN, HCI_DEV_ID) < 0 && errno != EALREADY) {
            ALOGW("HCIDEVDOWN(hci%u) returned: %s", HCI_DEV_ID, strerror(errno));
        }

        struct sockaddr_hci addr = {};
        addr.hci_family = AF_BLUETOOTH;
        addr.hci_dev = HCI_DEV_ID;
        addr.hci_channel = HCI_CHANNEL_USER;

        if (bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
            ALOGE("bind(hci%u, HCI_CHANNEL_USER) failed: %s", HCI_DEV_ID, strerror(errno));
            ::close(fd);
            cb_->initializationComplete(Status::INITIALIZATION_ERROR);
            return Void();
        }

        hci_fd_ = fd;
        if (inject_pipe_[0] < 0 && pipe2(inject_pipe_, O_NONBLOCK | O_CLOEXEC) < 0) {
            ALOGE("pipe2 failed: %s", strerror(errno));
        }
        running_.store(true);
        reader_thread_ = std::thread(&PxaBluetoothHci::reader_loop, this);

        ALOGI("Bound hci%u via HCI_CHANNEL_USER (fd=%d)", HCI_DEV_ID, hci_fd_);
        cb_->initializationComplete(Status::SUCCESS);
        return Void();
    }

    Return<void> sendHciCommand(const hidl_vec<uint8_t>& command) override {
        if (kEmulateLe && command.size() >= 3) {
            uint16_t opcode = command[0] | (command[1] << 8);
            int len = (opcode >> 10) == 0x08 ? le_return_len(opcode & 0x3ff) : -1;
            /* Read/Write LE Host Support (0x0C6C/0x0C6D) are unknown to a BR/EDR-only chip */
            if (opcode == 0x0c6c) len = 2;
            if (opcode == 0x0c6d) len = 0;
            if (len >= 0) {
                std::vector<uint8_t> ev = {0x0e, static_cast<uint8_t>(4 + len), 0x01,
                                           command[0], command[1], 0x00 /* success */};
                ev.resize(6 + len, 0);
                if ((opcode & 0x3ff) == 0x018) arc4random_buf(ev.data() + 6, len);
                inject_event(std::move(ev));
                return Void();
            }
        }
        send_h4_packet(H4_TYPE_COMMAND, command);
        return Void();
    }

    Return<void> sendAclData(const hidl_vec<uint8_t>& data) override {
        send_h4_packet(H4_TYPE_ACL, data);
        return Void();
    }

    Return<void> sendScoData(const hidl_vec<uint8_t>& data) override {
        send_h4_packet(H4_TYPE_SCO, data);
        return Void();
    }

    Return<void> close() override {
        std::lock_guard<std::mutex> lock(lock_);
        close_locked();
        return Void();
    }

private:
    void inject_event(std::vector<uint8_t> ev) {
        {
            std::lock_guard<std::mutex> lock(inject_lock_);
            inject_queue_.push_back(std::move(ev));
        }
        uint8_t one = 1;
        if (inject_pipe_[1] >= 0 && write(inject_pipe_[1], &one, 1) < 0) {
            ALOGW("inject wake failed: %s", strerror(errno));
        }
    }

    void deliver_injected(const sp<IBluetoothHciCallbacks>& cb) {
        uint8_t drain[64];
        while (read(inject_pipe_[0], drain, sizeof(drain)) > 0) {
        }
        std::deque<std::vector<uint8_t>> q;
        {
            std::lock_guard<std::mutex> lock(inject_lock_);
            q.swap(inject_queue_);
        }
        for (auto& ev : q) {
            hidl_vec<uint8_t> pkt;
            pkt.setToExternal(ev.data(), ev.size());
            if (cb) cb->hciEventReceived(pkt);
        }
    }

    void close_locked() {
        running_.store(false);
        if (hci_fd_ >= 0) {
            ::shutdown(hci_fd_, SHUT_RDWR);
            ::close(hci_fd_);
            hci_fd_ = -1;
        }
        if (reader_thread_.joinable()) {
            reader_thread_.join();
        }
        for (int& f : inject_pipe_) {
            if (f >= 0) ::close(f);
            f = -1;
        }
        inject_queue_.clear();
        cb_ = nullptr;
    }

    void send_h4_packet(uint8_t type, const hidl_vec<uint8_t>& payload) {
        std::lock_guard<std::mutex> lock(write_lock_);
        int fd = hci_fd_;
        if (fd < 0 || payload.size() == 0) {
            return;
        }
        struct iovec iov[2];
        iov[0].iov_base = &type;
        iov[0].iov_len = 1;
        iov[1].iov_base = const_cast<uint8_t*>(payload.data());
        iov[1].iov_len = payload.size();

        ssize_t written = writev(fd, iov, 2);
        if (written < 0) {
            ALOGE("writev(type=0x%02x, len=%zu) failed: %s",
                  type, payload.size(), strerror(errno));
        }
    }

    void reader_loop() {
        std::vector<uint8_t> buf(4096);
        while (running_.load()) {
            int fd = hci_fd_;
            if (fd < 0) {
                break;
            }
            struct pollfd pfds[2] = {{fd, POLLIN, 0}, {inject_pipe_[0], POLLIN, 0}};
            int pret = poll(pfds, 2, 500);
            struct pollfd& pfd = pfds[0];
            if (pret < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            if (pret > 0 && (pfds[1].revents & POLLIN)) {
                deliver_injected(cb_);
            }
            if (pret == 0 || !(pfd.revents & POLLIN)) {
                continue;
            }
            ssize_t n = read(fd, buf.data(), buf.size());
            if (n <= 1) {
                if (n < 0 && (errno == EINTR || errno == EAGAIN)) {
                    continue;
                }
                break;
            }
            sp<IBluetoothHciCallbacks> cb = cb_;
            if (!cb) {
                continue;
            }
            hidl_vec<uint8_t> pkt;
            pkt.setToExternal(buf.data() + 1, static_cast<size_t>(n - 1));
            switch (buf[0]) {
                case H4_TYPE_EVENT:
                    cb->hciEventReceived(pkt);
                    break;
                case H4_TYPE_ACL:
                    cb->aclDataReceived(pkt);
                    break;
                case H4_TYPE_SCO:
                    cb->scoDataReceived(pkt);
                    break;
                default:
                    ALOGW("Unknown H4 packet type 0x%02x", buf[0]);
                    break;
            }
        }
    }

    std::mutex lock_;
    std::mutex write_lock_;
    std::mutex inject_lock_;
    std::deque<std::vector<uint8_t>> inject_queue_;
    int inject_pipe_[2] = {-1, -1};
    int hci_fd_ = -1;
    std::atomic<bool> running_{false};
    std::thread reader_thread_;
    sp<IBluetoothHciCallbacks> cb_;
};

}  // namespace

int main() {
    android::hardware::configureRpcThreadpool(1, true);
    sp<IBluetoothHci> service = new PxaBluetoothHci();
    android::status_t status = service->registerAsService();
    if (status != android::OK) {
        ALOGE("Failed to register IBluetoothHci service: %d", status);
        return 1;
    }
    android::hardware::joinRpcThreadpool();
    return 0;
}
