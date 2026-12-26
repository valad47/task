### About

This is simple task library, that let you use more than one thread.

### Instalation

To install this library, you have to copy/symlink `src/task.lua` to your luarocks package folder.
For example, installing this library globally on Linux:
```
git clone https://github.com/VALAD47/task.git
cd task
sudo cp src/task.lua /usr/share/lua/5.4/
```

### Usage

First of all, you have to require this library:
```
local task = require("task")
```

Next step, you should wrap all your code into function, and then use `task.spawn(f)`, where `f` is function with your code.
At the end of your code, you must run `task.loop()` function, in order to all tasks work. Keep in mind, that this function creates infinity loop, that will only wnd when all tasks are done. If you want to this loop never end, simply change `task.CLOSE_WHEN_NO_JOBS` to `true`. If you want to integrate these loop into your own cycle, use function `task.step()` in your loop.

If you want to hold your function execution for `t` time, use `task.wait(t)`. 

If you want to create infinity loop, that will not suspend other tasks execution, simply write this:
```
while task.wait() do
    -- Your code --
end
```
It may a little slow down count of code repeating in second, but other your tasks will continue their work without troubles.

Keep in mind, that you have to call `task.wait()` in your wrapped functions, in order to other wrapped functions do their jobs in "multi-thread".

### Real threads

`task.truethread(f, ...)` runs `f(...)` in parallel, in a forked copy of the process, and returns a future. `future:await()` pauses only the current task and returns `true` with the results, or `false` with the error:
```
task.spawn(function()
    local future = task.truethread(function(n)
        return heavy(n)
    end, 42)
    local ok, result = future:await()
end)
task.loop()
```
Like `task.wait()`, `await` works only inside `task.spawn()` functions, not inside `f` itself.

`f` sees all variables, but its changes to them stay in the copy. It can return nil, booleans, numbers, strings, vectors, buffers and tables of these. Metatables are dropped. Returning functions, userdata, coroutines or cyclic tables gives an error.

While `f` runs, both sides can exchange messages. Outside use the future, inside `f` use `task.parent`:
```
task.spawn(function()
    local future = task.truethread(function()
        while true do
            local n = task.parent:receive()
            if n == nil then break end
            task.parent:send(heavy(n))
        end
    end)
    future:send(42)
    print(future:receive())
end)
task.loop()
```
- `send(value)` takes one value of the types above, except nil. It returns `false` if the other side is gone. `true` means the message was sent, not that it was read.
- `receive()` waits for the next message. It returns nil when the other side is gone and there are no messages left.
- `future:send()` and `future:receive()` pause only the current task and work only inside `task.spawn()` functions. `task.parent` functions block the whole copy.
- Messages wait in memory until they are received, so receive them if `f` sends a lot.

Not supported on Windows. Run the tests with `sh tests/run.sh`.
