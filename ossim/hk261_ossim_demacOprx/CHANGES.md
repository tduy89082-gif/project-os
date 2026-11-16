# Các thay đổi so với bản gốc

Mỗi mục ghi: lỗi → cách sửa → file. Test tương ứng nằm trong `input/` (cột "Test").

## Co-processor / DMA
| Lỗi | Cách sửa | File | Test |
|---|---|---|---|
| `dma_wait_all()` trả về khi worker *lấy* request ra khỏi hàng đợi chứ không phải khi copy *xong* → `read` ngay sau `dma_memcpy` lúc đúng lúc sai | Thêm cờ `busy`; chỉ coi engine rảnh khi `pending==0 && !busy` (condition variable thay cho polling) | dma_c_testbench.cpp | `tdma_sync` |
| Engine RTL copy theo từ 32-bit → độ dài không chia hết cho 4 ghi đè tối đa 3 byte kế bên | Bus mô phỏng byte-enable: `memory_bank_set_write_window()`, chỉ ghi các byte nằm trong `[dst, dst+len)`; đọc/ghi 32-bit không bao giờ vượt cuối RAM | sysbus.c/.h, dma_c_testbench.cpp | `tdma_tail` |
| Khoảng copy vượt ranh giới trang bị dịch địa chỉ một lần (các trang không liên tiếp về mặt frame) và không kiểm tra `offset+size` | Cắt theo trang, mỗi trang một descriptor; kiểm tra biên của cả 2 vùng; ghim trang nguồn khi nạp trang đích | libmem.c | `tdma_pages` |
| Process kết thúc / trang bị swap-out trong lúc DMA còn chạy → ghi vào frame đã trả/tái sử dụng | `free_pcb_memph()`, `kfree`, và đường swap-out đều gọi `dma_wait_all()` trước | libmem.c | `tdma2` |
| In "DMA completed" giả lúc khởi động, và 2 lần mỗi transfer; RTL có thể bị init 2 lần/đua | Chỉ còn đúng 1 dòng/transfer (từ DPI callback của RTL); khởi động RTL một lần bằng `std::call_once`; hàng đợi đầy thì chờ thay vì trả lỗi | dma_c_testbench.cpp, os.c | mọi test DMA |
| `rtl_dma_cleanup_simulation()` không bao giờ được gọi → file `rtl_trace.vcd` luôn rỗng | Gọi khi `dma_worker_stop()` | dma_c_testbench.cpp | — |
| **Segfault khi DMA lớn**: `cpu.c` định nghĩa `read()`/`write()` toàn cục, đè hàm cùng tên của libc; Verilator ghi VCD bằng `::write(fd,…)` nên nhảy vào hàm của `cpu.c` | Đổi thành `static` | cpu.c | `tdma_pages` (gốc: crash thất thường, exit 139) |

## Đọc file cấu hình (os.c)
* Dòng `KERNEL_BASE_ADDR` (đề §2.2.5: nằm **trước** dòng RAM) và dòng RAM được nhận diện theo hình dạng, thứ tự nào cũng được; hỗ trợ hex `0x...`; bỏ qua dòng trống. File thầy phát (không có dòng kernel) và file cũ của nhóm (dòng kernel nằm sau) vẫn chạy.
* Kiểm tra giá trị kernel base (khác 0, bội của 4096), RAM = 0, dòng process sai định dạng (trước đây chạy với rác). `%99s`/`path[256]` tránh tràn bộ đệm.
* Test: `tcfg_pdf_hex`, `tcfg_pdf_dec`.

## RAM nhỏ và thay trang
* RAM/swap nhỏ hơn 1 frame (vd. 2048 B với trang 4 KB) từng có **0 frame** → mọi `read/write` lỗi (`os_syscall`, `small_1K`). Nay làm tròn lên 1 frame và in `[CFG]`. (mm-memphy.c)
* Thay trang chỉ trong phạm vi process → process thứ 2 chạm bộ nhớ khi RAM đầy luôn lỗi "no free frame and no victim". Nay: ưu tiên trang cũ nhất của chính nó, nếu không có thì lấy trang cũ nhất của process khác (danh sách `vict_list`). Nạn nhân không bị mất khỏi FIFO khi swap đầy. (libmem.c, os-mm.h)
* Trường FPN của PTE chỉ 13 bit (8192 frame = 32 MB) nhưng config cho RAM 256 MB → frame ≥ 8192 sẽ bị "quấn" về frame nhỏ. Nay các frame không địa chỉ được sẽ bị loại khỏi free list và in `[CFG]`. (mm-memphy.c, os.c)
* Test: `os_syscall`, `os_1_mlq_paging_small_1K/4K`, `tswp_multi` (3 process, 1 frame).

## Đồng bộ (đề §2.4)
* Một khóa đệ quy duy nhất cho **mọi** thao tác bộ nhớ (alloc/free/read/write/kmalloc/copy/DMA/thoát process). Trước đây `__read`, `copy_*`, DMA, `free_pcb_memph` và free-list frame dùng chung không có khóa, còn `kmalloc` và `alloc` dùng hai mutex khác nhau. (libmem.c)
* `translate + truy cập byte` là một bước nguyên tử (`pg_getval/pg_setval`), nếu không process khác có thể cướp frame ở giữa.
* Bảng `tbl_pool` của mm64 (có `realloc`) được bảo vệ bằng `tbl_lock`. (mm64.c)
* `krnl_find_proc` quét queue không giữ `queue_lock`; `put/add_*proc` ghi vào `krnl` ngoài khóa. ThreadSanitizer báo cả hai. (sched.c)

## Kernel memory
* `kmalloc` rơi về frame **không liền kề** (chỉ in cảnh báo) → vi phạm "physically contiguous". Nay không có đoạn liền kề thì thất bại và trả frame. (libmem.c)
* `free` một vùng kmalloc đẩy địa chỉ kernel vào free list của **user**. Nay trả frame về pool và xóa mapping kernel; frame kmalloc cũng được trả khi process kết thúc. (libmem.c)

## Dọn code
* Bỏ `os.krnl_pgd = malloc(...)` không dùng; vòng lặp vô nghĩa `(&it - &it)` trong `__kmalloc`.
* `input/proc/tkm`: header ghi 10 lệnh nhưng chỉ có 9 → sửa thành 9.

## Chưa sửa (cố ý)
* Thuật toán MLQ (`get_mlq_proc`): quét lại từ prio 0 mỗi lần, hoàn quota khi queue rỗng. Hợp lệ nhưng khác gợi ý `curr_prio/curr_slot` trong template.
* `libmem.c` (user) vẫn tự xử lý page-fault/swap thay vì qua syscall `SYSMEM_SWP_OP`.
* `timer.c` (file của thầy): cờ `timer_stop` là race vô hại (ThreadSanitizer vẫn báo).
* Dòng `[libread]/[libwrite] ... FAILED` của `p0s/m0s/...` là do chính chương trình test của thầy truy cập vùng chưa alloc / ngoài vùng.

## Kiểm tra đã làm
* 33/33 file input chạy xong (exit 0).
* Stress toàn vẹn dữ liệu (4 CPU, RAM 1–16 frame, tới 95 swap-out/lần chạy): 400 lần, 0 sai dữ liệu, 0 treo, 0 crash (bản gốc: lỗi ở 30/30 lần với RAM ≤ 3 frame).
* ThreadSanitizer: 0 cảnh báo trong code bộ nhớ/DMA/scheduler (chỉ còn `timer_stop`).
* Sandbox không có Verilator: các file `Vdma_top*`, `dpi_rtl.cpp` **không bị sửa**, được link từ `.o` có sẵn. Hãy `make clean && make all` trên máy bạn để chắc chắn.
