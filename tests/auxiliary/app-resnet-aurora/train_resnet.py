#!/usr/bin/env python3
"""ResNet-50 DDP training on Imagenette for the Copper app test (Aurora, XCCL, 1 rank per tile).

Times what Copper can change and what it should not:
  t_import   python start -> torch/torchvision/ccl imported (env read through Copper or Lustre)
  t_init     process group + model + loader built
  t_first    first training step done (includes kernel JIT)
  step_s     median step time over the timed steps (should be identical across arms)
  t_total    python start -> end
Prints one RESULT line per rank and, on rank 0, the loss per logged step so arms can be compared.
Fixed seed and fixed step count; data order is deterministic (DistributedSampler seed).
"""
import time
T0 = time.time()
import os, sys, json, socket, statistics

from mpi4py import MPI  # noqa: F401  oneCCL with CCL_ATL_TRANSPORT=mpi needs MPI initialised first
# hashlib only after mpi4py: it loads the env's libcrypto.so.3 (no OPENSSL_3.0.1 symbol version), and then
# libmpi's /usr/lib64/libssl.so.3 fails to load against it (job 9295807).
import hashlib
import torch
import torch.distributed as dist
import torchvision
from torchvision import transforms, datasets
T_IMPORT = time.time()

rank = int(os.environ.get("RANK", os.environ.get("PALS_RANKID", 0)))
world = int(os.environ["WORLD_SIZE"])
local = int(os.environ.get("PALS_LOCAL_RANKID", 0))
arm = sys.argv[1]
data = sys.argv[2]
steps = int(os.environ.get("STEPS", 60))
warm = int(os.environ.get("WARM", 10))
bs = int(os.environ.get("BATCH", 64))
host = socket.gethostname().split(".")[0]

torch.manual_seed(0)
dev = torch.device(f"xpu:{local}")
torch.xpu.set_device(dev)
dist.init_process_group("xccl", init_method="env://", rank=rank, world_size=world, device_id=dev)

tf = transforms.Compose([transforms.RandomResizedCrop(224), transforms.RandomHorizontalFlip(),
                         transforms.ToTensor(), transforms.Normalize([0.485, 0.456, 0.406], [0.229, 0.224, 0.225])])
ds = datasets.ImageFolder(os.path.join(data, "train"), tf)
sampler = torch.utils.data.distributed.DistributedSampler(ds, num_replicas=world, rank=rank, shuffle=True, seed=0)
loader = torch.utils.data.DataLoader(ds, batch_size=bs, sampler=sampler, num_workers=int(os.environ.get("WORKERS", 4)),
                                     pin_memory=False, drop_last=True, persistent_workers=True)
model = torchvision.models.resnet50(num_classes=10).to(dev)
model = torch.nn.parallel.DistributedDataParallel(model, device_ids=[dev])
opt = torch.optim.SGD(model.parameters(), lr=0.1 * world * bs / 256, momentum=0.9, weight_decay=1e-4)
lossf = torch.nn.CrossEntropyLoss()
T_INIT = time.time()

step, epoch, times, losses, t_first = 0, 0, [], [], None
# Hash of the exact input tensors of the first HASH_BATCHES batches on this rank. Augmentation runs on the
# CPU in loader workers with seeds derived from manual_seed(0), so the bytes must be identical in every arm
# with the same world size: proves the images Copper served are the images on Lustre. (The loss curve is
# not usable for this: XPU kernels are nondeterministic and the curve drifts even between Lustre runs.)
hash_batches = int(os.environ.get("HASH_BATCHES", 3))
dhash = hashlib.sha256()
model.train()
while step < steps:
    sampler.set_epoch(epoch)
    for x, y in loader:
        t = time.time()
        if step < hash_batches:
            dhash.update(x.numpy().tobytes()); dhash.update(y.numpy().tobytes())
        x, y = x.to(dev, non_blocking=True), y.to(dev, non_blocking=True)
        opt.zero_grad(set_to_none=True)
        loss = lossf(model(x), y)
        loss.backward()
        opt.step()
        lv = loss.detach()
        dist.all_reduce(lv)
        lv = lv.item() / world          # .item() syncs the device, so the step time is real
        step += 1
        if t_first is None:
            t_first = time.time()
        if step > warm:
            times.append(time.time() - t)
        if step % 10 == 0 or step == 1:
            losses.append((step, round(lv, 4)))
        if step >= steps:
            break
    epoch += 1

dist.barrier()
T_END = time.time()
# Where torch really came from (catches a copied env silently loading from /opt).
maps = open("/proc/self/maps").read()
opt_libs = sorted({l.split()[-1] for l in maps.splitlines() if "/opt/aurora/" in l and "/frameworks/" in l})
step_med = statistics.median(times) if times else float("nan")
print("RESULT\t%s\t%d\t%s\t%.2f\t%.2f\t%.2f\t%.4f\t%.2f\t%d\t%s\t%s\t%d" % (
    arm, rank, host, T_IMPORT - T0, T_INIT - T0, t_first - T0, step_med, T_END - T0, len(opt_libs),
    os.path.dirname(torch.__file__), dhash.hexdigest()[:16], len(ds)), flush=True)
if rank == 0:
    print("LOSS\t" + json.dumps({"arm": arm, "world": world, "batch": bs, "losses": losses,
                                 "imgs_per_s": world * bs / step_med}), flush=True)
    if opt_libs:
        print("OPT_LIBS\t" + " ".join(opt_libs[:5]), flush=True)
dist.destroy_process_group()
