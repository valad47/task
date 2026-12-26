local task = require("task")
local system = require("system")
local io = require("io")

local finished = false

local function fails(pattern, f, ...)
    local ok, err = task.truethread(f, ...):await()
    assert(ok == false, "expected a failure")
    assert(string.find(tostring(err), pattern), `unexpected error: {err}`)
end

task.spawn(function()
    -- values, arguments and upvalues
    local up = 10
    local r = table.pack(task.truethread(function(a, b)
        return a + b + up, nil, "a\0b", true, vector.create(1, 2, 3), { 1, 2, x = { y = false } }, nil
    end, 1, 2):await())
    assert(r.n == 8 and r[1] == true and r[2] == 13 and r[3] == nil and r[4] == "a\0b" and r[5] == true)
    assert(r[6] == vector.create(1, 2, 3))
    assert(#r[7] == 2 and r[7][2] == 2 and r[7].x.y == false and r[8] == nil)

    local _, buf = task.truethread(function() return buffer.fromstring("hey") end):await()
    assert(buffer.tostring(buf) == "hey")
    assert(select("#", task.truethread(function() end):await()) == 1)

    -- larger than the pipe
    local ok, big = task.truethread(function() return string.rep("x", 5000000) end):await()
    assert(ok and #big == 5000000)

    -- failures
    fails("boom", function() error("boom") end)
    local _, err = task.truethread(function() error({ code = 7 }) end):await()
    assert(err.code == 7)
    fails("function", function() return print end)
    fails("yield", function() coroutine.yield() end)
    fails("cyclic", function()
        local t = {}
        for i = 1, 10 do t[i] = { parent = t } end
        return t
    end)
    fails("deep", function()
        local t = {}
        for _ = 1, 1000 do t = { t } end
        return t
    end)
    fails("without a result", function()
        system.exit(1)
    end)

    -- the grandchild must not keep the outer pipe open
    local start = task.__time()
    fails("without a result", function()
        task.truethread(function() task.__sleep(2) end)
        system.exit(1)
    end)
    assert(task.__time() - start < 1.5, "grandchild held the pipe")

    -- other tasks run during an await, several tasks share one future
    local ticks, woken = 0, 0
    local slow = task.truethread(function() task.__sleep(0.3) return "slow" end)
    task.spawn(function()
        while woken < 2 do ticks += 1 task.wait() end
    end)
    for _ = 1, 2 do
        task.spawn(function()
            local _, value = slow:await()
            assert(value == "slow")
            woken += 1
        end)
    end
    local cancelled = task.spawn(function() slow:await() error("cancelled task resumed") end)
    task.wait(0.1)
    task.cancel(cancelled)
    slow:await()
    task.wait(0.05)
    assert(woken == 2 and ticks > 10)
    assert(select(2, slow:await()) == "slow")

    -- children run at the same time
    start = task.__time()
    local futures = {}
    for i = 1, 4 do
        futures[i] = task.truethread(function() task.__sleep(0.3) return i end)
    end
    for i, future in futures do
        assert(select(2, future:await()) == i)
    end
    assert(task.__time() - start < 0.9, "children did not run in parallel")

    -- messages in both directions, before and after the result
    local echo = task.truethread(function()
        local count = 0
        while true do
            local message = task.parent:receive()
            if message == "stop" then break end
            count += 1
            task.parent:send({ echo = message })
        end
        task.parent:send(false)
        return count
    end)
    for _, message in { 1, "two", false, { 3 } } :: { any } do
        assert(echo:send(message) == true)
        local reply = echo:receive().echo
        assert(if type(message) == "table" then reply[1] == 3 else reply == message)
    end
    echo:send("stop")
    assert(select(2, echo:await()) == 4)
    assert(echo:receive() == false and echo:receive() == nil and echo:receive() == nil)
    assert(echo:send("late") == false)

    -- messages keep their order, and await does not need them to be received
    local many = task.truethread(function()
        for i = 1, 20000 do task.parent:send(i) end
        return "end"
    end)
    assert(select(2, many:await()) == "end")
    for i = 1, 20000 do assert(many:receive() == i) end
    assert(many:receive() == nil)

    -- both sides send more than the socket holds at the same time
    local large = task.truethread(function()
        task.parent:send(string.rep("c", 5000000))
        return #task.parent:receive()
    end)
    ticks = 0
    local ticker = task.spawn(function() while true do ticks += 1 task.wait() end end)
    assert(large:send(string.rep("p", 5000000)) == true)
    assert(#large:receive() == 5000000 and select(2, large:await()) == 5000000)
    assert(ticks > 1, "send blocked other tasks")

    -- a cancelled sender does not leave half of a message
    local slow_reader = task.truethread(function()
        task.__sleep(0.1)
        return #task.parent:receive(), task.parent:receive()
    end)
    local sender = task.spawn(function() slow_reader:send(string.rep("x", 5000000)) end)
    task.wait(0.03)
    task.cancel(sender)
    slow_reader:send("next")
    local _, size, following = slow_reader:await()
    assert(size == 5000000 and following == "next")

    -- a child that sends nonstop does not block other tasks
    local flood = task.truethread(function() while task.parent:send("x") do end end)
    ticks = 0
    for _ = 1, 1000 do assert(flood:receive() == "x") end
    assert(ticks > 100, "flood blocked other tasks")
    task.cancel(ticker)

    -- values that cannot be sent raise, and the connection still works
    local picky = task.truethread(function()
        local sent, message = pcall(task.parent.send, task.parent, print)
        task.parent:send(message)
        return sent, task.parent:receive()
    end)
    for _, value in { print, { print } } :: { any } do
        assert(not pcall(picky.send, picky, value))
    end
    assert(not pcall(picky.send, picky, nil))
    picky:send("fine")
    assert(string.find(picky:receive(), "function"))
    local _, sent, fine = picky:await()
    assert(sent == false and fine == "fine")

    -- a send that the child never reads fails, even when messages are still queued
    local quitter = task.truethread(function()
        for i = 1, 2000 do task.parent:send(i) end
    end)
    assert(quitter:send(string.rep("x", 5000000)) == false, "a lost message was reported as sent")

    -- a child that died wakes the receiver
    assert(task.truethread(function() system.exit(1) end):receive() == nil)

    -- a nested child talks to its own parent
    local outer = task.truethread(function()
        task.truethread(function() task.parent:send("inner") end)
        task.__sleep(0.05)
        task.parent:send("outer")
    end)
    assert(outer:receive() == "outer" and outer:receive() == nil)

    -- a dropped future ends receive in the child, even when a younger child is alive
    local path = "dropped-future" -- run.sh works in a temporary directory
    task.truethread(function()
        local message = task.parent:receive()
        if message == nil then io.WriteFile(path, "closed") end
    end)
    local younger = task.truethread(function() task.parent:receive() end)
    task.wait(0.05)
    for _ = 1, 3 do
        for _ = 1, 200 do table.create(100000, 0) end
        task.wait(0.05)
    end
    assert(io.ReadFile(path) == "closed", "the child did not notice the dropped future")
    younger:send("stop")

    -- ignored futures do not run out of file descriptors
    for _ = 1, 3000 do task.truethread(function() end) end

    finished = true
end)

task.loop()
assert(finished, "tests did not finish")

local ok = pcall(function() task.truethread(function() end):await() end)
assert(not ok, "await outside a task must raise")
assert(not pcall(function() task.parent:send(1) end), "task.parent outside a truethread must raise")

-- error output has no trailing newline
print("\ntruethread: ok")
