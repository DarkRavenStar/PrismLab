# Source/Jobs/GDB/JobsPrinters.py
"""Source/Jobs/GDB/JobsPrinters.py: GDB pretty-printers for the job system's rows (jobs::JobSystem, JobQueue, Job, lanes).

The same rows as Source/Jobs/Jobs.natvis, for GDB (Linux, MinGW, the VS Code cppdbg adapter with gdb).
Why it is needed: a Chase-Lev slot (jobs::JobSlot) is eight atomic words, so a raw queue shows numbers, not jobs.

Load it once per session:
    (gdb) source Source/Jobs/GDB/JobsPrinters.py
or in .vscode/launch.json of a gdb configuration:
    "setupCommands": [{ "text": "source ${workspaceFolder}/Source/Jobs/GDB/JobsPrinters.py" }]

Then `print system` shows "3 workers, CHASE_LEV_DEQUE" and expands to [queues] (one row per thread: [0] the creating thread,
[i] worker i, the last the foreign-thread queue in CHASE_LEV_DEQUE mode) and [thread stats]; `print system.m_Queues[1]`
shows the live range [m_Top, m_Bottom) of a Chase-Lev deque (or [m_Head, m_Tail) of a spin-locked ring) as Job rows,
oldest first. Reads libstdc++'s std::atomic layout (_M_i).
"""

import gdb

MAX_LISTED_JOBS = 1000  # a full ring holds 4096; the debugger view stops here, like MaxItemsPerView in the natvis


def _atomic(value):
    """The plain value inside a libstdc++ std::atomic (integral and pointer kinds keep it in _M_i)."""

    try:
        return value["_M_i"]
    except gdb.error:
        return value["_M_base"]["_M_i"]


def _job_from_words(words):
    """A JobSlot's eight atomic words read as the 64-byte jobs::Job they hold."""

    return words.address.cast(gdb.lookup_type("jobs::Job").pointer()).dereference()


class JobPrinter:
    def __init__(self, value):
        self.value = value

    def to_string(self):
        if int(self.value["m_RunFunction"]) == 0:
            return "(empty)"

        name = self.value["m_Name"]
        text = name.string() if int(name) != 0 else "job"

        return "%s  counter 0x%x" % (text, int(self.value["m_Counter"]))


class JobQueuePrinter:
    def __init__(self, value):
        self.value = value

    def _range(self):
        if int(self.value["m_Slots"]) != 0:
            return int(_atomic(self.value["m_Top"])), int(_atomic(self.value["m_Bottom"])), True

        return int(self.value["m_Head"]), int(self.value["m_Tail"]), False

    def to_string(self):
        if int(self.value["m_Slots"]) == 0 and int(self.value["m_Ring"]) == 0:
            return "(no ring)"

        first, end, is_chase_lev = self._range()
        queue_type = "Chase-Lev" if is_chase_lev else "spin-locked"

        return "%s  %d jobs  [%d, %d)" % (queue_type, end - first, first, end)

    def children(self):
        if int(self.value["m_Slots"]) == 0 and int(self.value["m_Ring"]) == 0:
            return

        first, end, is_chase_lev = self._range()
        mask = int(self.value["m_IndexMask"])

        for index in range(first, min(end, first + MAX_LISTED_JOBS)):
            if is_chase_lev:
                yield "[%d]" % index, _job_from_words(self.value["m_Slots"][index & mask]["m_Words"])
            else:
                yield "[%d]" % index, self.value["m_Ring"][index & mask]


class RingLanePrinter:
    """BlockingJobQueue and BackgroundJobQueue: a FIFO ring of m_Capacity jobs starting at m_Head."""

    def __init__(self, value):
        self.value = value

    def _queued(self):
        queued = self.value["m_QueuedCount"]

        return int(queued) if queued.type.code == gdb.TYPE_CODE_INT else int(_atomic(queued))

    def to_string(self):
        return "%d of %d queued, %d executed" % (self._queued(), int(self.value["m_Capacity"]), int(_atomic(self.value["m_ExecutedCount"])))

    def children(self):
        capacity = int(self.value["m_Capacity"])
        head = int(self.value["m_Head"])

        for index in range(min(self._queued(), MAX_LISTED_JOBS)):
            yield "[%d]" % index, self.value["m_Ring"][(head + index) % capacity]


class JobSystemPrinter:
    def __init__(self, value):
        self.value = value

    def to_string(self):
        queue_count = int(self.value["m_QueueCount"])

        if queue_count == 0:
            return "(not created)"

        return "%d workers, %s, %s" % (
            queue_count - 1,
            str(self.value["m_QueueType"]).split("::")[-1],
            str(self.value["m_WaitType"]).split("::")[-1],
        )

    def children(self):
        queue_count = int(self.value["m_QueueCount"])

        if queue_count == 0:
            return

        queues = self.value["m_Queues"]

        for index in range(int(self.value["m_ScannedQueueCount"])):
            yield "[queues][%d]" % index, queues[index]

        stats = self.value["m_ThreadStats"]

        for index in range(queue_count + 1):
            yield "[thread stats][%d]" % index, stats[index]

        for lane in ("m_OverflowLane", "m_BlockingLane", "m_BackgroundLane", "m_SharedRing"):
            if int(self.value[lane]) != 0:
                yield lane, self.value[lane].dereference()


def _lookup(value):
    name = value.type.strip_typedefs().unqualified().tag

    printers = {
        "jobs::Job": JobPrinter,
        "jobs::JobQueue": JobQueuePrinter,
        "jobs::BlockingJobQueue": RingLanePrinter,
        "jobs::BackgroundJobQueue": RingLanePrinter,
        "jobs::JobSystem": JobSystemPrinter,
    }

    printer = printers.get(name)

    return printer(value) if printer is not None else None


gdb.pretty_printers.append(_lookup)
