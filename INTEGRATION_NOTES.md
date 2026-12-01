# Ghi chú tích hợp (TV5)

Nhánh `tv5/integration` = `main` + `NguyenPart` (TV3) + `tv4-coprocessor-dma` (TV4) + sửa của TV5.

## Kết quả kiểm tra

| Hạng mục | Kết quả |
|---|---|
| `make all` cấu hình mặc định (MLQ + PAGING + MM64) | OK, 0 warning |
| `+ MM_FIXED_MEMSZ` | OK, 37/37, số lệnh lỗi giống hệt chế độ mặc định |
| Tắt `MM_PAGING` | OK |
| `./scripts/run_tests.sh 3` (37 input × 3 vòng) | 111/111 |
| `os_syscall_list` chạy 15 lần | không treo |
| `make dma && ./dma_testbench 0x1000 0x2000 1024` | 1024 byte, 1 ngắt raised/serviced |
| `tpriv`, `tcross` | FAULT đúng khi user chạm vùng kernel |
| `[PGSTAT]` | 5 lần đọc / 1 lần dịch (đúng 5 mức) |

## Sửa của TV5
- `os.c`: CPU tự dừng khi hàng đợi rỗng và loader đã xong. Trước đây `os_syscall_list` treo khoảng 1/4 số lần chạy. `done` chuyển thành `volatile`.
- `os.c`: `PAGING64_PAGESZ` có giá trị dự phòng khi tắt MM64.
- Bỏ file sinh ra khi build (`os`, `rtl_trace.vcd`) khỏi git, bổ sung `.gitignore`.
- Thêm `scripts/run_tests.sh`: in bảng `logs/summary.txt` (PASS, số tiến trình xong, số dòng lỗi ERR).
- Parser config ở chế độ `MM_FIXED_MEMSZ` không còn lệch dòng: đọc dòng `KERNEL_BASE_ADDR`, bỏ qua dòng kích thước bộ nhớ. Trước đây chỉ 4/37 test chạy được ở chế độ này.
- `memphy_struct.maxsz` đổi từ `int` sang `addr_t`. Ở chế độ FIXED, RAM 4 GB (`0x100000000`) bị tràn thành 0, nên RAM có 0 frame: mọi lệnh read/write đều thất bại âm thầm, và DMA gắn vào bus 0 byte. Lỗi này có từ code gốc của thầy.

## Chưa ghép: nhánh `tv2-paging-swap` (TV2)
Nhánh này được viết lại từ code gốc của thầy, không dựa trên `main`, nên:
- **Không build được** ở cả 64-bit (`pte_set_swap` lệch kiểu, thiếu `KERNEL_VA_BASE`) lẫn 32-bit.
- Xoá khoảng 20 hàm mà TV3/TV1 đang dùng: `mm_access_check` (bảo vệ user/kernel), `mm_lock`/`mm_unlock`, FIFO victim (`vict_register`, `pick_victim`…), `kmalloc_take_frames`, `MEMPHY_get_freefp_range`…
- Xung đột với TV3 ở `libmem.c` (3 chỗ), `mm-memphy.c` (1 chỗ) và với TV4 ở `libmem.c`.

Phần paging/swap trên `main` hiện đã chạy đúng (`tswp`, `tswp_multi`, `tnoswp`, `os_*_mlq_paging` đều pass). Đề nghị TV2: tạo nhánh mới từ `tv5/integration`, chỉ sửa những chỗ cần, chạy `./scripts/run_tests.sh 3` trước khi mở PR.

## Chế độ 32-bit (tắt MM64)
Code gốc của thầy cũng không build được ở 32-bit (`mm.c` đánh dấu "32 bit mode is deprecated"), và đề chỉ yêu cầu 64-bit. Đề nghị bỏ tổ hợp này khỏi mục tiêu "4 tổ hợp cờ".

## Tắt MLQ_SCHED
`include/sched.h` của thầy luôn tự `#define MLQ_SCHED`, nên tắt cờ này trong `os-cfg.h` không phải cấu hình được hỗ trợ.
