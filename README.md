# vnpu — QEMU 가상 NPU와 Linux DRM accel 드라이버

QEMU에 PCIe NPU 장치를 직접 설계·구현하고, 그 장치를 위한 Linux 커널 드라이버를
`drivers/accel/` 구조(DRM accel)로 만드는 프로젝트입니다.
목표는 작은 INT8 신경망(MNIST MLP) 추론을 사용자 공간 → 커널 → 장치까지 end-to-end로 돌리는 것입니다.

연산 성능보다 **드라이버 구조**에 초점을 둡니다. 장치와 드라이버 사이의 계약을 먼저 문서로 정하고,
장애 복구, 수명 관리, 동시성을 검증할 수 있도록 장치에 지연 모델과 장애 주입 기능을 넣었습니다.

```
사용자 공간   libnpu ── ioctl(/dev/accel/accel0) ──┐
커널          DRM accel 드라이버 (GEM, drm_sched)  ◄┘
                 │  MMIO(BAR0)   DMA(큐, job 버퍼, SG)   mmap(BAR2)
장치          QEMU NPU: 컨트롤러 ─ 큐 ─ 펌웨어 검증 ─ 연산 엔진 ─ 장치 메모리
```

## 진행 상황

| 단계 | 내용 | 상태 |
|---|---|---|
| 0 | 설계 문서: 레지스터 맵, 큐/job 형식, 상태 머신, ioctl 목록 ([DESIGN.md](DESIGN.md)) | 완료 |
| 1 | QEMU 장치: PCIe + FLR, CTRL/CSTS, 장치 메모리 BAR, SQ/CQ, MSI-X, 펌웨어 검증, 연산 엔진, 장애 주입 | 완료 (qtest 59개 통과) |
| 2 | 드라이버: accel 등록, 컨트롤러 리셋 handshake, admin 큐, 펌웨어 로딩, `GET_PARAM` | 완료 |
| 3 | job 큐 생성, GEM BO(호스트 shmem) + mmap. 장치 메모리 BO는 이후로 미룸 | 완료 |
| 4 | `drm_sched` 기반 job 제출, GEMM/ReLU/DMA, MNIST 데모 | 완료 (MNIST 정확도 97.78%, CPU 참조와 비트 단위로 같음) |
| 5 | `dma_fence` / `drm_syncobj` 비동기 제출, 벤치마크 | 진행 중 (syncobj 비동기 제출과 벤치마크 완료) |
| 6 | job timeout → 리셋 복구, 장애 주입 테스트, unbind 안전성 (KASAN/lockdep) | 예정 |
| 7 | 자동 회귀 테스트, debugfs/tracepoint | 예정 |

**2단계에서 된 것:** probe가 DESIGN.md 4.4의 1~5번을 모두 거쳐 장치를 쓸 수 있는 상태로 만들고,
사용자 공간이 `GET_PARAM` ioctl로 장치 정보를 읽을 수 있습니다.

- PCI probe(`devm_drm_dev_alloc`, `pcim_*`), 64비트 DMA 마스크, BAR0 매핑과 BAR2 위치 기록, ID/VERSION 확인
- EN=0 → RDY=0 리셋 handshake(timeout 포함)
- MSI-X 벡터(큐마다 하나), SQ/CQ ring(phase 비트로 완료 판별, CQE 여러 개를 IRQ 한 번에 처리)
- admin 큐: AQA/ASQ/ACQ 설정 → EN=1 → RDY=1, cid로 완료를 짝짓는 admin 명령, 상태 코드 → errno
- `GET_PARAM(DEVMEM_SIZE)`로 admin 경로(SQ → 장치 → CQ → MSI-X)를 확인하고 BAR2 크기와 비교
- 펌웨어: `request_firmware()` → DMA 버퍼에 복사 → `FW_LOAD` → `FW_STS=READY` 확인
- 실패와 remove 때 RDY=0을 확인한 뒤에만 ring과 펌웨어 버퍼를 해제(devres 순서로 보장),
  `drm_dev_unplug` → 컨트롤러 정지, `/dev/accel/accel0` 등록
- uapi 헤더(`include/uapi/drm/vnpu_accel.h`)와 `DRM_IOCTL_NPU_GET_PARAM`: 장치 버전, 펌웨어 버전,
  job 큐 수, 장치 메모리 크기. probe에서 알아 둔 값을 돌려주고, 장치가 뽑힌 뒤에는 `-ENODEV`

**3단계에서 된 것:** job 큐가 장치에 만들어지고, 사용자 공간이 BO를 만들어 mmap으로 읽고 쓸 수 있습니다.

- job 큐(qid 1 ~ CAP.NQ): ring과 IRQ는 EN=1 전에 할당하고(`vnpu_queues_alloc`), 펌웨어가 READY가 된 뒤
  admin `CREATE_CQ`(인터럽트 사용) → `CREATE_SQ`로 장치에 알린다(`vnpu_queues_create`).
  복구 때 다시 부를 수 있도록 할당과 생성을 나눴다. 아직 job은 보내지 않는다.
- `DRIVER_GEM` + shmem 헬퍼로 HOST BO. `BO_CREATE`(크기 1 ~ 256MiB, 종류 검증) → handle,
  `BO_INFO` → 종류, 크기, mmap offset. 삭제는 DRM 코어의 `GEM_CLOSE`.
  DMA 주소는 사용자에게 돌려주지 않는다. DEVICE BO는 아직 `-EOPNOTSUPP`
- 드라이버 헤더를 부분별로 나눔(`vnpu_ring.h`, `vnpu_admin.h`, `vnpu_fw.h`, `vnpu_gem.h`)
- 게스트 시험 `tests/get_param.c`, `tests/bo.c`

**4단계에서 된 것:** 사용자 공간이 명령 묶음(job)을 제출하면 장치가 실행하고, 완료를 기다릴 수 있습니다.

- `SUBMIT`: 사용자 명령(32바이트 칸)을 검증하고, DMA 명령의 `(BO handle, 오프셋, 길이)`를 shmem SG 조각으로
  번역해 job 버퍼를 만든다. GEMM/RELU/REQUANT 인자는 장치가 실행 전에 검증하므로 그대로 넘긴다.
- `drm_sched`: fd마다 entity 하나, job 큐마다 스케줄러 하나. BO의 `dma_resv`로 암시적 의존성을 걸고,
  job의 finished fence를 BO에 단다. 완료 IRQ가 cid로 job을 찾아 hw fence를 signal한다.
- `BO_WAIT`: BO를 쓰는 job이 모두 끝날 때까지 기다린다(절대 시각 timeout). job이 실패했으면 `-EIO`.
- 실패 경로: 장치가 거부한 job은 `-EIO`, 5초 안에 끝나지 않은 job(CQE 유실)은 그 job만 `-ETIMEDOUT`으로
  끝내고 큐는 계속 쓴다. remove 때 장치가 버린 job은 `-ECANCELED`. 장치 리셋 복구는 6단계.
- job 큐는 하나(q1)만 쓴다. 큐끼리는 동시에 실행되고 장치 메모리를 나누지 않아서, 여러 큐를 쓰려면
  job 사이의 의존성 관리가 먼저 필요하다.
- 시험 `tests/submit.c`: 왕복, RELU, GEMM+bias, 실패 → `-EIO`, 입력 검증, job 100개, close 중 job,
  `--timeout`(QEMU `-global npu.inject-cqe-drop=1`). job 실행 중 unbind도 KASAN 없이 정리된다.
- 게스트 커널에 `CONFIG_DRM_SCHED=y`가 필요하다(숨은 심볼이라 `CONFIG_DRM_ACCEL_AMDXDNA=y`로 select).

**MNIST 데모:** 사용자 공간 → ioctl → drm_sched → SQ → 장치 → CQ → MSI-X → fence까지 end-to-end로
INT8 신경망 추론이 돕니다.

- `tools/mnist_train.py`(호스트, numpy): 784-128-10 MLP를 학습하고 대칭 INT8로 양자화한다.
  은닉층 배율은 REQUANT의 `mult / 2^shift`로 바꾸고, 장치 연산을 정수로 흉내 내 정확도를 미리 계산한다.
- `tests/mnist.c`(게스트): 가중치를 job 하나로 장치 메모리에 한 번 올리고, 이미지 batch마다
  `DMA_H2D → GEMM → REQUANT → RELU → GEMM → DMA_D2H` job을 보낸다. 같은 계산을 CPU로 해서 점수(int32)가
  비트 단위로 같은지 확인한다.
- 결과: 시험 1만 장 정확도 **97.78%**(float32 97.79%), CPU 참조 구현과 다른 이미지 **0개**.
- batch를 키우면 job 수가 줄어 처리량이 오른다(2000장 기준). 장치는 지연 모델(job 10µs + MAC당 1ns)로
  시간을 흉내 내므로 절대 속도보다 경향을 본다.

  | batch | job 수 | 시간 | 장/s |
  |---|---|---|---|
  | 1 | 2000 | 0.479 s | 4179 |
  | 10 | 200 | 0.340 s | 5877 |
  | 100 | 20 | 0.330 s | 6066 |
  | 1000 | 2 | 0.309 s | 6465 |

- 같은 BO에 쓰는 job끼리도 장치에서 겹쳐 흐른다. 같은 스케줄러 안의 의존성은 drm_sched가 앞 job의
  "장치에 들어감"만 기다리고, 큐 하나는 순서대로 실행되기 때문이다(`-trace npu_*`에서 앞 job이 끝나기
  전에 다음 doorbell이 보인다).

**5단계에서 된 것:** job 하나하나를 syncobj로 기다리고 이을 수 있어서, CPU와 NPU가 동시에 일하는
비동기 제출이 됩니다.

- `SUBMIT`에 `in_syncs`(기다릴 syncobj 배열)와 `out_sync`(끝나면 signal될 syncobj)를 붙였다.
  드라이버는 `DRIVER_SYNCOBJ`를 켜고, in syncobj의 fence를 drm_sched 의존성으로 걸고,
  out syncobj에 job의 finished fence를 넣는다. 4단계 프로그램(16바이트 인자)도 그대로 돈다.
- 시험 `tests/submit.c`의 syncobj 부분: 이 job만 기다리기, 다른 fd로 syncobj를 넘겨 의존성 걸기,
  사슬(A → B → C), 실패한 job의 fence 에러(sync_file status -EIO), 예전 인자, 입력 검증.
- `tests/mnist.c -m sync|async`: batch마다 CPU 전처리(이미지 복사 + `-w` µs/장의 일) → SUBMIT → 기다림 →
  후처리. sync는 번갈아 하고, async는 입력/출력 BO와 syncobj를 2벌 두고 파이프라인으로 돌린다.
  `-B`가 아래 표를 낸다(2000장, 모든 실행의 점수가 CPU 참조와 비트 단위로 같음).

  | batch | 전처리 µs/장 | sync | async | 향상 |
  |---|---|---|---|---|
  | 1 | 0 | 0.950 s (2105 장/s) | 0.637 s (3139 장/s) | 1.49x |
  | 10 | 0 | 0.393 s (5089 장/s) | 0.330 s (6054 장/s) | 1.19x |
  | 100 | 0 | 0.317 s (6311 장/s) | 0.307 s (6507 장/s) | 1.03x |
  | 1 | 100 | 1.200 s (1666 장/s) | 0.824 s (2427 장/s) | 1.46x |
  | 10 | 100 | 0.588 s (3400 장/s) | 0.361 s (5538 장/s) | 1.63x |
  | 100 | 100 | 0.520 s (3848 장/s) | 0.330 s (6056 장/s) | 1.57x |

  전처리가 없으면 sync가 잃는 것은 job마다의 왕복(SUBMIT, IRQ, 깨우기) 동안 NPU가 쉬는 시간이라
  job이 작을수록(batch 1) 차이가 크다. 전처리가 있으면 sync는 CPU 시간 + NPU 시간, async는 둘 중
  큰 쪽에 가까워진다(batch 100: 0.20 s + 0.31 s ≈ 0.52 s → 0.33 s).

**다음:** 실패 상세 전달, DEVICE BO, 여러 큐(5단계 나머지), 장치 리셋 복구(6단계).

## 설계에서 신경 쓴 점

자세한 내용은 [DESIGN.md](DESIGN.md)에 있습니다.

- **사용자 공간은 DMA 주소를 다루지 않는다.** ioctl은 `(BO handle, 오프셋)`만 받고, 드라이버가 범위를
  검증한 뒤 장치 주소와 SG 목록으로 바꿉니다. 장치는 받은 주소를 그대로 믿기 때문입니다.
- **RDY=0이면 장치는 게스트 메모리에 접근하지 않는다.** 드라이버는 RDY=0을 확인한 뒤에만 큐와 버퍼를
  해제합니다. remove, shutdown, 복구 경로가 모두 이 약속에 기댑니다.
- **모든 리셋(EN 1→0, FLR, 시스템 리셋)은 같은 초기 상태로 돌아간다.** 그래서 job timeout 복구 경로가
  probe 경로와 같아집니다. 큐를 하나씩 지우는 명령을 일부러 두지 않았습니다.
- **job은 스스로 완결되고, 실행 전에 전체를 검증한다.** 장치는 job 버퍼를 한 번에 복사해 온 뒤 복사본만
  보므로, 검증 후에 게스트가 내용을 바꾸는 문제(TOCTOU)가 생기지 않습니다. 하나라도 틀리면 아무 명령도
  실행하지 않습니다.
- **큐마다 4KiB doorbell 페이지, MSI-X는 전용 BAR.** 나중에 doorbell 하나만 사용자 공간에 매핑하는
  구조로 확장해도 다른 큐나 MSI-X 테이블이 노출되지 않습니다.
- **연산량에 비례하는 지연 모델.** 연산은 즉시 끝나지만 CQE는 `job-ns + MAC 수 × mac-ns` 뒤에 옵니다.
  지연이 0이면 비동기 제출, batching, polling의 효과를 측정할 수 없기 때문입니다.
- **장애 주입.** QOM 속성으로 CQE drop(job timeout 재현)과 CFS(치명적 오류)를 실행 중에 켤 수 있습니다.
- **GEMM/ReLU/REQUANT의 반올림과 overflow를 모두 정의했다.** 사용자 공간의 CPU 참조 구현과 비트 단위로
  같은 결과가 나오는지 검증하기 위해서입니다.

## 디렉터리 구조

```
DESIGN.md                장치-드라이버 계약 (레지스터, 큐, job, 상태 코드, ioctl)
driver/                  Linux 커널 모듈 (vnpu.ko)
  npu_hw.h               장치와 드라이버가 공유하는 계약 헤더 (원본)
  vnpu_drv.c / .h        PCI/DRM 등록, probe/remove, 컨트롤러 enable/disable
  vnpu_ring.c            SQ/CQ ring: 할당, 제출, CQ 처리, MSI-X 핸들러 (admin/job 큐 공통)
  vnpu_admin.c           MSI-X 벡터, admin 큐 설정, admin 명령(GET_PARAM, FW_LOAD)
  vnpu_fw.c              펌웨어 로딩: request_firmware → DMA 버퍼 → FW_LOAD → READY 확인
  vnpu_gem.c             GEM shmem BO: BO_CREATE, BO_INFO, BO_WAIT
  vnpu_job.c             job 제출: SUBMIT 검증·번역, drm_sched, 완료 IRQ, timeout, 취소
qemu/
  hw/npu/                QEMU 장치 모델
    ctrl.c               PCIe + FLR, BAR0 레지스터, BAR2 장치 메모리, BAR4 MSI-X, EN/RDY/CFS, 리셋
    queue.c              doorbell, SQ/CQ, CQ full 처리, MSI-X 통지, admin 명령
    fw.c                 FW_LOAD: 헤더와 CRC 검사
    engine.c             SUBMIT_JOB: 복사, 전체 검증, DMA/GEMM/RELU/REQUANT, 지연 모델
    npu_hw.h             → driver/npu_hw.h (symlink)
  0001-hw-npu-add-build-integration.patch   QEMU 빌드 시스템에 hw/npu 연결
tests/npu_qtest.py       드라이버 없이 qtest 프로토콜로 장치 계약을 확인 (59개 항목)
include/uapi/drm/
  vnpu_accel.h           사용자 공간 인터페이스 (ioctl 번호와 구조체). 드라이버와 사용자 공간이 함께 쓴다
tests/get_param.c        게스트에서 GET_PARAM ioctl 시험
tests/bo.c               게스트에서 BO_CREATE / BO_INFO / mmap / BO_WAIT 시험
tests/submit.c           게스트에서 SUBMIT 시험 (왕복, 연산, 실패, 입력 검증, timeout)
tests/mnist.c            게스트에서 MNIST 추론 데모 (CPU 참조 구현과 비교)
tools/mkfw.py            펌웨어 이미지 생성기
tools/mnist_train.py     MNIST MLP 학습과 INT8 양자화 (호스트, numpy) → data/
scripts/run.sh           게스트 실행 스크립트
```

## 빌드와 실행

개발 환경: Linux 7.2-rc5, QEMU 11.0.91 (upstream `300438ffbb`), x86_64.

### QEMU 장치

```sh
cd qemu-src                                   # upstream QEMU 트리
git apply /path/to/vnpu/qemu/0001-hw-npu-add-build-integration.patch
ln -s /path/to/vnpu/qemu/hw/npu hw/npu        # 장치 소스를 레포에서 바로 쓴다
./configure --target-list=x86_64-softmmu && make -C build
```

### 장치 시험 (게스트 불필요)

```sh
QEMU_BUILD=/path/to/qemu-src/build tests/npu_qtest.py
```

레지스터, EN/RDY/CFS 전환, admin 명령과 펌웨어 로딩, 큐 생성, MLP 한 층 job
(H2D → GEMM → RELU → REQUANT → D2H, CPU 참조 구현과 비교), job 검증, CQ full,
장애 주입, 리셋을 확인합니다.

### 드라이버

커널에 `CONFIG_DRM_ACCEL=y`와 `CONFIG_DRM_SCHED=y`가 필요합니다(`CONFIG_DRM_SCHED`는 숨은 심볼이라
`CONFIG_DRM_ACCEL_AMDXDNA=y` 등으로 켭니다). 디버깅용으로 `CONFIG_KASAN`, `CONFIG_PROVE_LOCKING`을
켜고 개발하고 있습니다.

```sh
make -C driver KDIR=/path/to/linux
tools/mkfw.py npu_fw.bin                      # 펌웨어 이미지. 드라이버가 probe에서 읽는다
scripts/run.sh                                # 게스트 부팅. 레포가 /vnpu로 마운트된다
```

게스트에서:

```sh
insmod /vnpu/driver/vnpu.ko
dmesg | grep vnpu                             # v1.0, firmware npu_fw.bin v1.0, 4 job queue(s), ...
ls /dev/accel/                                # accel0
/vnpu/tests/get_param                         # GET_PARAM 시험. PASSED가 나와야 한다
```

`tests/*`는 호스트에서 미리 빌드해 둡니다 (게스트에는 컴파일러가 없어서 정적 링크).

```sh
for t in get_param bo submit mnist; do gcc -static -O2 -Wall -I include/uapi -o tests/$t tests/$t.c; done
```

### MNIST 데모

호스트에서 한 번 학습합니다(numpy, CPU로 10초 정도). MNIST 원본 `*.gz` 4개를 받아 둔 디렉터리를 줍니다.

```sh
python3 -m venv ~/venv && ~/venv/bin/pip install numpy
~/venv/bin/python tools/mnist_train.py --mnist /path/to/mnist --out data
```

게스트에서:

```sh
insmod /vnpu/driver/vnpu.ko
/vnpu/tests/mnist              # 1만 장. -b batch, -n 장 수, -s 그림으로 보여 줄 장 수
/vnpu/tests/mnist -m async -w 100     # syncobj 파이프라인 (-m sync와 비교)
/vnpu/tests/mnist -n 2000 -B          # sync / async 벤치마크 표
```

timeout 경로는 `scripts/run.sh -global npu.inject-cqe-drop=1`로 띄운 뒤 `/vnpu/tests/submit --timeout`으로
봅니다.

펌웨어는 레포 최상위의 `npu_fw.bin`을 읽습니다. `run.sh`가 부팅 인자에 `firmware_class.path=/vnpu`를
넣어 두므로 initramfs에 따로 넣지 않아도 됩니다. 다른 이미지로 실패 경로를 시험하려면
`insmod vnpu.ko firmware=<레포 기준 경로>`를 씁니다.

장치 이벤트는 `scripts/run.sh -trace 'npu_*'`, 드라이버가 잘못 쓴 레지스터는 `-d guest_errors`로 봅니다.

`run.sh`는 가상 IOMMU(`intel-iommu`, 부팅 인자 `intel_iommu=on iommu.strict=1`)를 기본으로 켭니다.
장치의 DMA가 IOMMU 번역을 거치므로 드라이버가 DMA API로 매핑하지 않은 주소에 장치가 접근하면 막히고
dmesg에 `DMAR` fault가 남습니다. 모든 시험과 MNIST 데모가 켠 상태와 끈 상태(`IOMMU=0 scripts/run.sh`)
양쪽에서 통과합니다.

## 참고한 코드

- Linux `drivers/accel/` — ivpu, amdxdna, ethosu, rocket (probe 흐름, 펌웨어 로딩, BO_WAIT 방식)
- QEMU `hw/nvme/ctrl.c` — CC.EN/CSTS.RDY handshake, 리셋, FLR

## 라이선스

GPL-2.0. 커널 드라이버는 `GPL-2.0-only`, QEMU 장치와 도구는 `GPL-2.0-or-later`입니다
(파일별 SPDX 헤더 참고).
