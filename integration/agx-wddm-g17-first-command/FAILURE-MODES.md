# Failure modes: the first command of a session is refused

The first submit after a start or a cold restart opens the one GPU job that every program shares, and
the job is built around that submit's first command. A program takes the job over from another with a
hand-off, and the hand-off needs a job whose last command finished
(`agxw_g17_job_handoff_ready`). The submit used to open the job first and check the rest afterwards. A
refusal in between left a job whose first command never ran: no other program could take it over, and
the refused program's device is in error, so it does not submit again either. The GPU was then blocked
for everybody, with nothing reported.

## What can go wrong

- **F1. A later command of the first submit is refused.** Its check needed the open job, so it came
  after the open.
- **F2. The memory of the first submit is refused.** The pages it writes, or the CPU copies it reads,
  are checked late in the submit.
- **F3. The first command itself is refused.** The open refuses it before anything is published: no
  job may stay behind, and the next program opens its own.
- **F4. The driver's own objects are not mapped right after the open.** This can only be asked once
  the job exists. A render job is then unusable for everybody, which must be reported as a lost GPU,
  not left as a silent block.
- **F5. A compute is refused after the open.** Its queue is allocated at its first run and its stream
  is read again then. Nothing of a compute job belongs to the program before that, so the next program
  must be able to take the job over.
- **F6. A render job that never ran is handed over.** Its first generation holds the refused program's
  draw and would replay it in another program's memory. It must stay refused.
- **F7. The open loses the GPU.** It reports the loss itself: counted once, and the write set is not
  given back to the CPU as if nothing had happened.
- **F8. Later commands are checked after the first one runs.** With the job opened last, commands 2 and
  up of the first submit are checked when they are published: they wait in the queue until the first one
  retired. A refusal there must break only that program, run nothing after it, and still report the
  submit's fence exactly once.
- **F9. The normal first submit changes.** The first render is still published as a replay of the
  open's command, exactly once and without a hand-off; a held submit (helper page) still opens nothing.
- **F10. The write set is lost or released twice.** On every path it is owned by the command in flight,
  or cancelled, or quarantined, once.
- **F11. The first render of a compute-first job is refused.** The job gets its graphics part at the
  first render, long after the open, and from any program: the one that opened it or one that took it
  over. That part is built around the render, as in F6, so a refusal after it was built (a new object is
  not mapped, or the submit refuses) blocks everybody again. It must be reported from the submit and
  from the queue. The report turns the GPU off until a restart, so it must not come
  - when the render was refused before anything was built;
  - while the first render still runs: the job then looks the same, but is only not ready yet;
  - for a compute-first job whose last compute is not settled yet;
  - on the chips with the other firmware (M2 and others). Their job has its graphics part from the open and
    is handed over without a render. Right after a command its counters can lag, and then it is refused as
    not ready although nothing is wrong.

## How it is tested

`python3 run.py --out DIR` runs the driver's own submit, open, hand-off and drain (cut out of the driver
source) on a model of the rest (`cases.c`), and the real job core for F5, F6 and F11 (`core.c`). It then plants
one error per mode and requires that mode's own case to fail. `DIR/result.json` holds the verdict and the
hashes of the sources. This is a host test: it does not replace a run on Windows.
