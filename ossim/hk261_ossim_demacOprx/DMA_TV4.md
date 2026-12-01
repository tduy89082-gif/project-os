# TV4 — Co-processor DMA: thiết kế, test, tài liệu cho report

Phần này gom mọi thứ TV5 cần để đưa vào report/slide, và mọi thứ các thành viên khác cần biết về giao diện với co-processor.

> **Trạng thái kiểm chứng.** Đã build và chạy `./run_dma_tests.sh` trên **Verilator 5.032 thật** (Ubuntu trong WSL2): **13/13 test đạt**. Log trích bên dưới là log thật (`output/dma/*.log`). Các con số đo được trên RTL thật: 8198 chu kỳ RTL cho 4096 B, 2054 chu kỳ cho 1024 B (≈ 8 chu kỳ/word), 6 chu kỳ đọc + 3 chu kỳ ghi trên bus cho mỗi word 32 bit.

## 1. Đối chiếu yêu cầu → cài đặt → bằng chứng

| Yêu cầu (phân công TV4 / đề) | Cài đặt | Bằng chứng |
|---|---|---|
| Khởi tạo RTL trong thread co-processor | `co_processor()` (os.c) → `dma_worker_start()` (std::call_once: `rtl_dma_init_simulation` + tạo worker). Process gọi `dma_memcpy` sớm cũng khởi tạo được, chỉ một lần | dòng `[COPROC] ... asynchronous DMA worker started` |
| `dma_done_callback` = đường ngắt | RTL gọi qua DPI → chốt 1 IRQ (số thứ tự, id descriptor, thời điểm) trong `sysbus.c`. RTL thread **không** chạy code kernel | `[COPROC] ... DMA completed -> IRQ#n raised` |
| CPU gửi request rồi chạy tiếp; ngắt báo xong (1đ) | `do_dma()` chỉ đưa descriptor vào vòng 64 ô rồi return; CPU kiểm tra ngắt **giữa hai lệnh** và cả **khi đang chờ engine** (`dma_set_isr`) | các dòng `CPU n: ... executed 'calc' while DMA is busy` nằm giữa `SUBMIT` và `IRQ`; dòng `ISR: serviced DMA IRQ#n` |
| Log có timestamp chứng minh CPU không bị chặn | mọi dòng có `t=…us` (đồng hồ monotonic) + `slot=` (time slot của timer) | mục 5 |
| `sysbus.c`: bank, get_ptr, DPI đọc/ghi | bus gắn thẳng vào `mram.storage` (`memory_bank_bind_storage`); DPI ghép/tách word 32-bit **từng byte** (little endian), byte-enable cho phần đuôi; không bao giờ vượt cuối RAM | `[BUS] DMA bus bound to OS physical memory`, test `tdma_tail` |
| `dma_memcpy`: VA→PA qua MMU rồi đưa PA cho DMA (1đ MMU + 1đ co-processor truy cập bộ nhớ) | `libmem_dma_memcpy`: 2 lần dịch qua MMU, cắt theo trang (frame không liên tiếp), ghim trang nguồn khi nạp trang đích, kiểm tra biên 2 vùng | `[dma_memcpy] ... va=0x1000->pa=0x0  va=0x3000->pa=0x2000`, test `tdma_pages`, `tdma_big` |
| Test `make dma && ./dma_testbench 0x1000 0x2000 1024`, `tdma`, input + log riêng | testbench độc lập **tự kiểm chứng** (PASS/FAIL + exit code); 5 input mới; `run_dma_tests.sh` | mục 4 |
| Trả lời câu hỏi: ngắt, DMA, I/O bất đồng bộ | mục 6 | — |

## 2. Luồng của một lệnh `dma_memcpy` (CPU → bus → RTL → ngắt)

```
 CPU thread (cpu.c → libmem_dma_memcpy)                  DMA worker thread               RTL (Verilator)
 ─────────────────────────────────────                   ─────────────────               ───────────────
 mm_lock()
 VA → PA qua MMU (nguồn, rồi đích; ghim nguồn)
 cắt theo trang: mỗi trang 1 descriptor
 do_dma(): vòng đợi ← {src PA, dst PA, len}   SUBMIT
 (vòng đầy → back-pressure, CPU chờ ô trống)
 mm_unlock(), CPU chạy lệnh kế tiếp ...........   ←──── không chờ ────→
                                                         lấy descriptor        START
                                                         (DMA_LATENCY_US)
                                                         set write-window  ──► reset + nạp descriptor
                                                                               đọc word @src (bus)  ┐ lặp
                                                                               ghi word @dst (bus)  ┘ N/4 lần
                                                                               ch_done ↑
                                                         ◄─ DPI ───────────── dma_done_callback()  → IRQ#n chốt, log
                                                         kiểm tra rc, ch_error, byte count, verify  DONE
 giữa 2 lệnh (hoặc lúc đang chờ):  dma_irq_take()  ──► ISR: log "serviced IRQ#n (raised Xus ago)"
```

Những điểm thiết kế cần nhớ khi trả lời vấn đáp:

* **Bus address = offset trong MEMRAM** (base 0). RTL có địa chỉ 64 bit, dữ liệu 32 bit. Vì bus trỏ vào `mram.storage` nên engine thấy đúng những byte mà MMU dịch tới — không có "bank riêng".
* **Ngắt:** chân `irq` của RTL bị khóa (`intr_en = 0` trong RTL), thông báo hoàn thành đi qua DPI `dma_done_callback`. Mình coi đó là đường ngắt: callback chỉ *chốt* ngắt; CPU mới là bên chạy handler (đúng Hình 8: bước 4 tạo ngắt, bước 5 CPU chuyển sang handler, bước 6 tiếp tục).
* **Hàng rào (fence) dữ liệu:** `dma_wait_all()` được gọi trong `libread`, `libwrite`, `libkmem_copy_from_user/to_user`, `kfree_region`, `evict_one_page` (swap-out) và `free_pcb_memph` (process kết thúc) → CPU không đọc đích khi chưa xong, frame không bị tái sử dụng khi engine còn dùng. `dma_wait_all` chỉ trả về khi `pending == 0 && !busy` (lỗi cũ: trả về lúc worker *lấy* request).
* **Hạn chế đã biết:** fence là "chờ mọi DMA đang bay" (bảo thủ, đơn giản), chưa lọc theo frame. Process đọc ngay sau `dma_memcpy` sẽ bị chặn đúng bằng thời gian còn lại của transfer (phụ thuộc dữ liệu — hợp lý). Cải tiến có thể làm sau: `dma_wait_range(pa, len)`.

### Bảng khóa của phần co-processor (gửi TV1 để gộp vào bảng "lock nào bảo vệ biến nào")

| Khóa | Bảo vệ | Ghi chú thứ tự khóa |
|---|---|---|
| `g_dma_lock` (std::mutex, dma_c_testbench.cpp) | vòng descriptor `g_req/g_head/g_tail`, `g_pending`, `g_busy`, `g_stop`, `g_next_id` | không giữ khi gọi RTL, khi chạy ISR, khi lấy `mm_lock`. Thứ tự: `mm_lock` → `g_dma_lock`. Worker **không bao giờ** lấy `mm_lock` nên `dma_wait_all` gọi trong lúc giữ `mm_lock` không bị deadlock |
| `g_irq_lock` (pthread mutex, sysbus.c) | hàng đợi IRQ + bộ đếm raised/serviced + id descriptor hiện hành | khóa lá (không lấy khóa nào khác) |
| `std::atomic` / `__atomic` | `g_completed/g_failed/g_bytes_moved/g_words_moved/g_busy_us`, bộ đếm bus | chỉ thống kê |
| không khóa (có chủ đích) | write-window của bus (chỉ thread đang lái RTL chạm vào); `g_isr`, `g_latency_us`, `g_verify` (ghi một lần trước khi tạo worker / CPU) | ThreadSanitizer: 0 cảnh báo ở phần DMA |

## 3. Các thay đổi trong đợt này (TV4)

| File | Thay đổi |
|---|---|
| `sysbus.h/.c` | đồng hồ µs + hook time slot; bộ điều khiển ngắt (`dma_irq_take/raised/serviced/pending`); bộ đếm truy cập bus; đọc/ghi word ghép từng byte |
| `dma_c_testbench.cpp` | descriptor có id; log `SUBMIT/START/IRQ/DONE` có timestamp; `DMA_LATENCY_US`; tự kiểm chứng từng descriptor (`DMA_VERIFY`); từ chối descriptor chồng lấn; `dma_inflight`, `dma_print_summary`, `dma_set_isr`; testbench độc lập có verify + `async` + `--selftest` |
| `dpi_rtl.cpp/.h` | **sửa ngưỡng chu kỳ cố định 100000** (RTL tốn ~8 chu kỳ/word nên mọi transfer > ~25 KB sẽ bị báo lỗi; trên mô hình RTL, bản gốc trả `rc=-1` cho transfer 384 KiB, bản mới chạy đúng. Từ OS chỉ gửi descriptor ≤ 4 KiB nên lỗi này chủ yếu chặn testbench độc lập); đối chiếu `ch_error` và `ch_bytes_transferred` với descriptor; `DMA_TRACE=0` tắt VCD; `dpi_rtl_dma_last_cycles()` |
| `os.c` | `cpu_poll_coprocessor` + ISR (CPU kiểm tra ngắt giữa lệnh / lúc chờ), hook slot, bọc `#ifdef MM_PAGING` quanh đoạn gắn bus, xử lý ngắt còn lại khi tắt máy, in thống kê cuối |
| `libmem.c` | chỉ thêm timestamp vào dòng `[dma_memcpy]` |
| `input/tdma_async, tdma_burst, tdma_2cpu, tdma_big` (+ `input/proc/…`) | test mới |
| `run_dma_tests.sh` | build + chạy toàn bộ + kiểm tra tự động + lưu log vào `output/dma/` |

## 4. Cách chạy

```bash
make clean && make all && make dma          # TV5: nhớ build sạch trên máy có Verilator
./dma_testbench 0x1000 0x2000 1024          # lệnh theo đề: copy + verify, exit 0 = PASS
./dma_testbench 0x1000 0x2000 4096 async    # CPU làm việc trong lúc DMA chạy, đếm số vòng lặp
./dma_testbench --selftest                  # 13 kích thước/căn lề + 1 ca chồng lấn
./os tdma_async                             # chạy OS với một input
DMA_LATENCY_US=3000 ./os tdma_async         # kéo dài transfer để thấy rõ chồng lấn CPU/DMA
./run_dma_tests.sh                          # cả ma trận, ghi output/dma/*.log, exit 0 nếu đạt hết
```

Biến môi trường (tùy chọn): `DMA_LATENCY_US` (độ trễ bus mỗi descriptor), `DMA_VERIFY=0` (bỏ kiểm chứng từng descriptor), `DMA_TRACE=0` (không ghi `rtl_trace.vcd`; mặc định **bật** khi chạy tay, script tắt cho nhẹ — chạy `DMA_TRACE=1 ./dma_testbench …` rồi mở `rtl_trace.vcd` bằng GTKWave để chụp waveform cho report).

### Ma trận test

| Test | Mục đích | Kiểm tra tự động |
|---|---|---|
| `tb_spec`, `tb_selftest` | RTL + bus độc lập: mọi kích thước/căn lề; không ghi ra ngoài vùng (canary 8 byte); từ chối chồng lấn | `[TB] PASS`, exit 0 |
| `tb_async`, `tb_async_latency` | không đồng bộ không cần OS: `do_dma` trả về ngay, đếm vòng lặp công việc tới khi ISR | ISR nhận sau N vòng lặp |
| `tdma`, `tdma2` | dma_memcpy 1 byte / 256 byte, đọc lại | giá trị READ |
| `tdma_sync` | đọc ngay sau DMA không bao giờ thấy dữ liệu cũ (lỗi gốc của `dma_wait_all`) | READ = 77 |
| `tdma_tail` | độ dài không chia hết 4: byte kế bên không bị ghi đè | READ = 9, 100, 101, 102 |
| `tdma_pages` | copy 10000 B qua 3 trang không liên tiếp frame | 4 giá trị biên |
| `tdma_async` | **bằng chứng bất đồng bộ**: lệnh `calc` chạy khi DMA bận; ISR | `executed … while DMA is busy` > 0 |
| `tdma_burst` | 3 `dma_memcpy` liên tiếp → hàng đợi sâu 3 | 3 descriptor, 3 IRQ |
| `tdma_2cpu` | 2 CPU, 2 process cùng dùng engine; CPU nào rảnh nhận ngắt | dữ liệu đúng cả hai process |
| `tdma_big` | 74 descriptor > 64 ô: back-pressure của vòng đợi | `ring was full` trong log, dữ liệu đúng |

Mọi test OS còn tự kiểm: `raised == serviced`, mỗi `SUBMIT` có đúng một `DONE rc=0 verify=OK`, không có dòng lỗi.

## 5. Cách đọc log (dùng cho demo và report)

```
[BUS] DMA bus bound to OS physical memory (1048576 bytes at 0x7ba878eff010)
[DMA] t=      55us slot=6    SUBMIT desc#1 pid=1 pa 0x0 -> 0x2000 len=4096 (1 in flight) - CPU does not wait
[DMA] t=      91us slot=6    SUBMIT desc#2 pid=1 pa 0x1000 -> 0x3000 len=4096 (2 in flight) - CPU does not wait
[dma_memcpy] t=      93us pid=1 rgid 0->1 va=0x1000->pa=0x0  va=0x3000->pa=0x2000 len=8192 rc=0 (queued as 2 page-sized descriptors, CPU continues)
	CPU 0: t=      94us slot=6    pid=1 executed 'dma_memcpy' while DMA is busy (2 in flight)
[DMA] t=     104us START  desc#1 pa 0x0 -> 0x2000 len=4096 (waited 48us in ring) | src=09 00 00 00 | dst_before=00 00 00 00
	CPU 0: t=     148us slot=7    pid=1 executed 'calc' while DMA is busy (2 in flight)
	CPU 0: t=     181us slot=8    pid=1 executed 'calc' while DMA is busy (2 in flight)
	CPU 0: t=     210us slot=9    pid=1 executed 'calc' while DMA is busy (2 in flight)
	CPU 0: t=     238us slot=10   pid=1 executed 'calc' while DMA is busy (2 in flight)
[COPROC] t=    5083us DMA completed -> IRQ#1 raised to the CPU (desc#1)
[DMA] t=    5152us DONE   desc#1 rc=0 rtl_cycles=8198 busy=5048us verify=OK | dst_after=09 00 00 00
	CPU 0: t=    5131us slot=11   ISR: serviced DMA IRQ#1 (desc#1, raised 48us ago) (taken while the CPU waits for the engine)
[COPROC] t=   10210us DMA completed -> IRQ#2 raised to the CPU (desc#2)
[DMA] t=   10239us DONE   desc#2 rc=0 rtl_cycles=8198 busy=5080us verify=OK | dst_after=05 00 00 00
[CPU] pid=1 READ r1+0 -> value=9 stored in regs[2]
	CPU 0: t=   10292us slot=11   ISR: serviced DMA IRQ#2 (desc#2, raised 82us ago) (taken between two instructions)
[DMA] summary: 2 descriptor(s) completed (0 failed), 8192 byte(s) moved, engine busy 10128us in total
[DMA] interrupts: 2 raised, 2 serviced, 0 still pending
[BUS] accesses by the co-processor: 12288 read cycle(s), 6144 write cycle(s) for 2048 word(s) (6.0 read + 3.0 write cycles per 32-bit word)
```
(trích từ `output/dma/tdma_async.log`, chạy với `DMA_LATENCY_US=2000`; mỗi descriptor busy ≈ 5 ms gồm 2 ms độ trễ bus mô phỏng cộng thời gian mô phỏng RTL. Dòng do hai thread in nên có thể lệch thứ tự nhỏ so với `t=`, ví dụ `DONE` và `ISR` ở trên: hãy dựa vào `t=`.)

Ba điều cần chỉ cho giảng viên:

1. **Bất đồng bộ (1đ):** `SUBMIT` lúc t=55–91µs và lệnh `dma_memcpy` kết thúc lúc 93µs; các lệnh `calc` chạy ở t=148–238µs trong khi `IRQ#1` mới lên ở t=5083µs → CPU không bị chặn suốt ~5 ms. Ngắt được phục vụ 48µs sau khi lên (độ trễ ngắt); CPU lúc đó đang kẹt ở lệnh `read` chờ dữ liệu nhưng vẫn nhận ngắt.
2. **CPU truy cập qua MMU (1đ):** dòng `[dma_memcpy] … va=0x1000->pa=0x0  va=0x3000->pa=0x2000`: địa chỉ ảo → vật lý do MMU dịch; copy dài 8192 B bị cắt thành 2 descriptor vì các trang không liên tiếp frame.
3. **Co-processor truy cập bộ nhớ (1đ):** dòng `[BUS] DMA bus bound to OS physical memory` + `START … pa 0x0 -> 0x2000`: engine nhận **địa chỉ vật lý** và đọc/ghi từng word 32 bit trên bus tới cùng mảng `mram.storage`; `verify=OK` nghĩa là toàn bộ vùng đích khớp vùng nguồn; thống kê 6 chu kỳ đọc + 3 chu kỳ ghi cho mỗi word là chi phí bus của engine.

## 6. Trả lời câu hỏi (ngắt, DMA, I/O bất đồng bộ)

**Câu 1. Vì sao I/O dùng ngắt (interrupt-driven) tốt hơn thăm dò (polling)? Mô phỏng này thể hiện thế nào?**
Với polling, CPU phải liên tục hỏi thiết bị "xong chưa", nên mọi chu kỳ chờ đều bị lãng phí (busy waiting). Với ngắt (Hình 8), CPU ra lệnh cho thiết bị rồi chạy tiếp công việc khác; khi thiết bị xong hoặc lỗi nó kéo đường ngắt; CPU, giữa hai lệnh, thấy ngắt đang chờ, lưu ngữ cảnh, chạy trình xử lý ngắt (ISR), rồi quay lại process bị gián đoạn. Cái giá phải trả là chi phí vào/ra ISR (lưu/khôi phục ngữ cảnh) và độ trễ ngắt, nên với thiết bị rất nhanh hoặc transfer rất nhỏ, polling (hoặc kết hợp, ví dụ gộp ngắt) có thể rẻ hơn; ISR cũng phải ngắn, chỉ xác nhận và đánh dấu hoàn thành. Trong mô phỏng: `dma_done_callback` là đường ngắt (chỉ chốt IRQ), CPU lấy ngắt bằng `dma_irq_take()` giữa các lệnh (và cả khi đang kẹt chờ dữ liệu), ISR ghi log "serviced IRQ#n, raised Xus ago" — con số X chính là độ trễ ngắt.

**Câu 2. DMA mang lại lợi ích gì so với programmed I/O, và OS phải trả giá gì?**
Với programmed I/O, CPU tự đọc từng word vào thanh ghi rồi ghi ra đích, nên CPU bận 100% suốt transfer (ở đây khoảng 2054 chu kỳ cho 1 KiB, tức ~8 chu kỳ/word). Với DMA, CPU chỉ nạp descriptor (nguồn, đích, độ dài) rồi làm việc khác; engine làm chủ bus, di chuyển dữ liệu và báo bằng ngắt, nên CPU được giải phóng và thông lượng cao hơn. Giá phải trả: (i) chi phí dựng descriptor và tranh chấp bus; (ii) engine dùng **địa chỉ vật lý**, nên OS phải dịch địa chỉ ảo → vật lý, và vì các trang liên tiếp về địa chỉ ảo không liên tiếp về frame nên phải cắt transfer theo trang (mỗi trang một descriptor); (iii) frame đang tham gia transfer không được bị swap-out hay tái sử dụng (ghim trang nguồn khi nạp trang đích; `dma_wait_all` trước swap/free/thoát process); (iv) độ dài không chia hết bề rộng bus cần byte-enable để không ghi đè byte kế bên (`tdma_tail`); (v) với phần cứng thật còn có vấn đề nhất quán cache.

**Câu 3. I/O bất đồng bộ khác đồng bộ thế nào, và gây ra những rủi ro gì?**
Bất đồng bộ cho phép chồng lấn tính toán và I/O (CPU chạy `calc` trong lúc DMA chạy), cải thiện sử dụng CPU và thông lượng. Đổi lại, kết quả chưa sẵn sàng khi lệnh trả về nên xuất hiện các hazard dữ liệu: đọc đích trước khi xong sẽ thấy dữ liệu cũ, sửa nguồn khi đang copy làm hỏng bản sao, free hoặc swap-out frame đang dùng làm engine ghi vào frame của người khác. Mọi hazard này cần cơ chế đồng bộ: hàng rào (`dma_wait_all`), thông báo hoàn thành (ngắt), hoặc chặn process tại điểm phụ thuộc dữ liệu. Ngoài ra cần xử lý: hàng đợi hữu hạn (back-pressure khi vòng đợi đầy — `tdma_big`), lỗi báo muộn (kết quả chỉ biết qua `rc`/`verify`/`ch_error` sau này chứ không phải giá trị trả về của lệnh), và thứ tự hoàn thành. Một lỗi thật đã gặp trong code gốc minh họa điều này: `dma_wait_all()` trả về khi worker *lấy* request ra khỏi hàng đợi thay vì khi copy *xong*, nên `read` ngay sau `dma_memcpy` lúc đúng lúc sai (test `tdma_sync`).

## 7. Việc cần người khác / lưu ý khi tích hợp

* **TV5 (build):** (a) đã build và test thành công với **Verilator 5.032** (Ubuntu/WSL2, `apt install verilator` của Ubuntu 24.04). File RTL sinh sẵn dùng `VerilatedModel` nên cần **Verilator ≥ 5**: `apt` của Ubuntu 22.04 chỉ có 4.x, không build được; (b) tổ hợp cờ **không có `MM64`** hiện **không build được từ bản gốc**: `os.c` (`read_config`) dùng `PAGING64_PAGESZ`, macro này không được khai báo khi tắt `MM64` (lỗi biên dịch `'PAGING64_PAGESZ' undeclared`). Không liên quan DMA nhưng ảnh hưởng ma trận 4 tổ hợp; (c) các file DMA mới đã được kiểm tra compile được ở cả 4 tổ hợp cờ.
* **TV1:** đưa bảng khóa ở mục 2 vào bảng chung; `cpu_poll_coprocessor` trong `os.c` là hàm mới chạy trong `cpu_routine` (một dòng gọi sau `run(proc)`).
* **TV2:** chỉ có một thay đổi ở `libmem.c` (không đụng logic paging/swap): thêm `t=…us` vào dòng log `[dma_memcpy]`.
* **Log mặc định nhiều dòng hơn:** các test có DMA in thêm dòng `SUBMIT/START/DONE/ISR`; các test không DMA không đổi (đã so sánh 33 input gốc: cùng kết quả).
