# sbpipe — Character Device Driver hoạt động như Pipe

---
## 1. Cấu trúc thư mục dự án

```
MiniProject/
  Makefile                 # Makefile tổng điều phối build và test
  README.md                # Tài liệu hướng dẫn
  driver/
    Makefile               # Kbuild Makefile biên dịch sbpipe.ko
    sbpipe.h                # Cấu trúc ring buffer và thiết bị
    sbpipe.c               # Mã nguồn kernel module sbpipe
  tests/
    Makefile               # Biên dịch bộ test C (-Wall -Wextra -Werror -pthread)
    test_common.h          # Macro kiểm thử, CRC32, định nghĩa gói tin stress test
    test_basic.c           # Bộ kiểm thử chức năng (TC-01 đến TC-13)
    test_stress.c          # Stress test đa luồng (TC-15: >= 4 writers, >= 4 readers, >= 60s)
  scripts/
    run_all_tests.sh       # Script tự động chạy toàn bộ bộ test + TC-14 + kiểm tra dmesg
    run_buggy_demo.sh      # Script demo bản driver cố ý bỏ lock để chứng minh test bắt được lỗi
    run_qemu_tests.sh      # Script chính chạy toàn bộ bộ test + TC-14 + dmesg trong QEMU
  logs/                    # Thư mục lưu log kiểm thử và dmesg (phục vụ Phụ lục báo cáo)
```

---
## 2. Môi trường thực thi & Yêu cầu hệ thống

* **Nền tảng kiểm thử chính:** QEMU (`x86_64`, kernel `5.15.163-edu`, `2` CPUs, RAM `2G`).
* **Máy host biên dịch:** Ubuntu 24.04.2 LTS (`x86_64`), `gcc 13.3.0`, `GNU Make 4.3`, mã nguồn nhân đã build sẵn tại `~/linux-5.15.163` và ảnh đĩa `~/rootfs.img`.
* **Lưu ý:** Luôn chạy QEMU với tối thiểu **2 CPU** (`-smp 2` trở lên) để đảm bảo kiểm thử đúng các tình huống tranh chấp đồng thời (race condition).

---
## 3. Hướng dẫn biên dịch cho QEMU (`5.15.163-edu`)

Thực hiện các lệnh sau trên máy host Ubuntu để biên dịch cả bản driver chuẩn, bản driver cố ý bỏ lock (`BUG_NOLOCK=1`) và bộ test C (liên kết tĩnh `-static` để chạy độc lập trên QEMU):

### Bước 1: Tạo thư mục tạm chứa file chạy cho QEMU

```bash
mkdir -p /tmp/sbpipe_qemu
```

### Bước 2: Biên dịch kernel module `sbpipe.ko` và `sbpipe_buggy.ko`

```bash
cd ~/MiniProject/driver

# 1. Biên dịch bản chuẩn (có mutex)
make KDIR="$HOME/linux-5.15.163" clean
make KDIR="$HOME/linux-5.15.163"
cp sbpipe.ko /tmp/sbpipe_qemu/sbpipe.ko

# 2. Biên dịch bản cố ý bỏ lock (-DSBPIPE_BUG_NOLOCK) phục vụ kiểm chứng phát hiện lỗi
make KDIR="$HOME/linux-5.15.163" clean
make KDIR="$HOME/linux-5.15.163" BUG_NOLOCK=1
cp sbpipe.ko /tmp/sbpipe_qemu/sbpipe_buggy.ko

# 3. Khôi phục bản build chuẩn trong thư mục driver/
make KDIR="$HOME/linux-5.15.163" clean
make KDIR="$HOME/linux-5.15.163"
```

### Bước 3: Biên dịch tĩnh bộ kiểm thử C và copy script chạy test

```bash
cd ~/MiniProject/tests
gcc -Wall -Wextra -Werror -O2 -static -pthread -o /tmp/sbpipe_qemu/test_basic test_basic.c
gcc -Wall -Wextra -Werror -O2 -static -pthread -o /tmp/sbpipe_qemu/test_stress test_stress.c

chmod +x ~/MiniProject/scripts/run_qemu_tests.sh
cp ~/MiniProject/scripts/run_qemu_tests.sh /tmp/sbpipe_qemu/

# Kiểm tra đủ 5 file trong /tmp/sbpipe_qemu/
ls -lh /tmp/sbpipe_qemu/
```

---
## 4. Hướng dẫn khởi chạy QEMU và chạy kiểm thử

### Bước 1: Khởi chạy QEMU

```bash
qemu-system-x86_64 \
  -kernel ~/linux-5.15.163/arch/x86/boot/bzImage \
  -hda ~/rootfs.img \
  -append "root=/dev/sda rw console=ttyS0" \
  -nographic \
  -m 2G \
  -smp 2 \
  -netdev user,id=net0,hostfwd=tcp::2222-:22 \
  -device e1000,netdev=net0
```

### Bước 2: Chép 5 file từ máy host sang QEMU qua SSH (cổng 2222)

Mở một terminal mới trên máy host Ubuntu và chạy:

```bash
scp -P 2222 /tmp/sbpipe_qemu/* student@127.0.0.1:/tmp/
```

### Bước 3: Chạy toàn bộ bộ kiểm thử bên trong QEMU

Trong cửa sổ QEMU, chuyển sang quyền `root` (`sudo -i`) và chạy:

```sh
# Chuyển file vào thư mục làm việc và cấp quyền thực thi
mkdir -p /root/sbpipe_test
mv /tmp/sbpipe.ko /tmp/sbpipe_buggy.ko /tmp/test_basic /tmp/test_stress /tmp/run_qemu_tests.sh /root/sbpipe_test/
chmod +x /root/sbpipe_test/run_qemu_tests.sh /root/sbpipe_test/test_basic /root/sbpipe_test/test_stress
cd /root/sbpipe_test

# 1. Chạy trọn bộ kiểm thử bản chuẩn (TC-01..TC-15, capacity=4096 & 256, stress 60s, kiểm tra dmesg)
./run_qemu_tests.sh
echo "Exit code: $?"

# 2. Chạy demo bản cố ý bỏ lock để chứng minh bộ test phát hiện được lỗi đồng thời
./run_qemu_tests.sh buggy
```

### Bước 4: Lấy log từ QEMU về thư mục `logs/` trên máy host

Trong QEMU (`root`):

```sh
cp /root/sbpipe_test/*.log /tmp/
chmod 644 /tmp/*.log
```

Trên máy host Ubuntu:

```bash
scp -P 2222 student@127.0.0.1:/tmp/*.log ~/MiniProject/logs/
ls -lh ~/MiniProject/logs/
```

Ba file log nguyên bản được lưu lại gồm:

* `logs/qemu_test_output.log`: Toàn bộ kết quả chạy TC-01 đến TC-15.
* `logs/qemu_dmesg_output.log`: Toàn bộ log kernel `dmesg` trong suốt quá trình kiểm thử.
* `logs/qemu_buggy_demo.log`: Bằng chứng bộ test phát hiện lỗi đồng thời trên bản bỏ lock.


---
## 5. Bảng đối chiếu Đặc tả — Test Case

| Mã TC | Yêu cầu trong đặc tả | Thành phần kiểm thử |
| :--- | :--- | :--- |
| **TC-01** | Tạo tự động `/dev/sbpipe0`, `/dev/sbpipe1` (major động, `cdev`, `class`, `device`) | `tests/test_basic` |
| **TC-02** | Hai thiết bị độc lập; tham số `capacity` (mặc định 4096 & tùy chỉnh 256) | `tests/test_basic` + `run_qemu_tests.sh` |
| **TC-03** | `open()` gọi `stream_open()`, `lseek()` trả về `-ESPIPE` | `tests/test_basic` |
| **TC-04** | `read()` có dữ liệu: FIFO, tối đa số byte yêu cầu, xóa khỏi buffer, wrap-around | `tests/test_basic` |
| **TC-05** | `read()` khi buffer rỗng và còn writer $\rightarrow$ ngủ cho đến khi có dữ liệu | `tests/test_basic` |
| **TC-06** | `read()` khi buffer rỗng và không còn writer $\rightarrow$ trả về `0` (EOF) | `tests/test_basic` |
| **TC-07** | `write()` khi còn chỗ trống $\rightarrow$ lưu nhiều byte nhất có thể | `tests/test_basic` |
| **TC-08** | `write()` khi buffer đầy $\rightarrow$ ngủ cho đến khi reader giải phóng chỗ | `tests/test_basic` |
| **TC-09** | `write()` tối đa 64 byte $\rightarrow$ lưu nguyên tử toàn bộ, không bao giờ xen kẽ | `tests/test_basic` |
| **TC-10** | `read()`/`write()` mở với `O_NONBLOCK` khi lẽ ra phải ngủ $\rightarrow$ trả về `-EAGAIN` | `tests/test_basic` |
| **TC-11** | `read()`/`write()` đang ngủ nhận tín hiệu (signal) $\rightarrow$ trả về `-ERESTARTSYS` (`EINTR`) | `tests/test_basic` |
| **TC-12** | `read()`/`write()` với con trỏ user không hợp lệ $\rightarrow$ trả về `-EFAULT`, buffer không đổi | `tests/test_basic` |
| **TC-13** | `poll()` báo đọc được (`POLLIN`), ghi được (`POLLOUT`), hết writer (`POLLHUP`) và đánh thức đúng | `tests/test_basic` |
| **TC-14** | `rmmod` bị từ chối khi còn file mở; gỡ sạch không để lại gì khi đóng hết | `scripts/run_qemu_tests.sh` |
| **TC-15** | Stress test $\ge 4$ writers + $\ge 4$ readers, $\ge 60$ giây, mỗi byte được đọc đúng 1 lần | `tests/test_stress` |
| **DMESG** | Không xuất hiện `Oops`, `BUG`, `WARNING` hay cảnh báo lock trong suốt quá trình kiểm thử | `scripts/run_qemu_tests.sh` |