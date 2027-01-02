// Prioritized Task Scheduling: scheduler, TaskController, TaskSignal
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// A part of its own, loaded on first use; see regLazy() in js_engine.cc

R"JS(
(function(G, _H) {
  'use strict';
  const _own = _H.__brwsr_own_event, _sys = _H.__brwsr_sys;
  const { secret, follow } = _H.__brwsr_abort, dispatch = _H.__brwsr_dispatch;
  _H.__brwsr_per_window((W, own) => {
  const TypeError = (own || G).TypeError, Promise = (own || G).Promise;
  const priorities = ['background', 'user-visible', 'user-blocking'];
  const toPriority = (v, where) => {
    const s = `${v}`;
    if (!priorities.includes(s)) throw new TypeError(where + "The provided value '" + s + "' is not a valid enum value of type TaskPriority.");
    return s;
  };
  const dictionary = (v, where, type) => {
    if (v === undefined || v === null) return {};
    if (typeof v !== 'object' && typeof v !== 'function') throw new TypeError(where + "The provided value is not of type '" + type + "'.");
    return v;
  };

  // --- Signals with a priority ---
  const signals = new WeakMap(); // { priority, changing, tasks, source, dependents }
  const signalOf = (s) => { const d = signals.get(s); if (!d) throw new TypeError('Illegal invocation'); return d; };
  class TaskSignal extends G.AbortSignal {
    constructor(...given) { // key, priority
      super(given[0]);
      const priority = given[1];
      signals.set(this, { priority, changing: false, tasks: new Set(), dependents: new Set() });
    }
    static any(list, init = undefined) {
      const where = "Failed to execute 'any' on 'TaskSignal': ";
      const all = Array.from(list), given = dictionary(init, where, 'TaskSignalAnyInit').priority;
      const from = given instanceof TaskSignal ? given : null, signal = new TaskSignal(secret, from ? from.priority : given === undefined ? 'user-visible' : toPriority(given, where));
      follow(signal, all);
      if (from) signals.get(from).dependents.add(signal);
      return signal;
    }
    get priority() { return signalOf(this).priority; }
  }
  _H.__brwsr_handler_attributes(TaskSignal.prototype, ['prioritychange']);
  const changePriority = (signal, priority) => {
    const s = signalOf(signal);
    if (s.changing) throw new G.DOMException("Failed to execute 'setPriority' on 'TaskController': Cannot change the priority while a 'prioritychange' event is in progress.", 'NotAllowedError');
    if (s.priority === priority) return;
    s.changing = true;
    const previousPriority = s.priority;
    s.priority = priority;
    for (const task of s.tasks) move(task);
    try {
      dispatch.call(signal, _own('TaskPriorityChangeEvent', 'prioritychange', { previousPriority }, W.TaskPriorityChangeEvent));
      for (const d of s.dependents) changePriority(d, priority);
    } finally { s.changing = false; }
  };
  class TaskController extends G.AbortController {
    constructor(init = undefined) {
      const where = "Failed to construct 'TaskController': ", given = dictionary(init, where, 'TaskControllerInit').priority;
      super(secret, new TaskSignal(secret, given === undefined ? 'user-visible' : toPriority(given, where)));
    }
    setPriority(priority) {
      const where = "Failed to execute 'setPriority' on 'TaskController': ";
      if (!arguments.length) throw new TypeError(where + '1 argument required, but only 0 present.');
      changePriority(this.signal, toPriority(priority, where));
    }
  }
  _H.__brwsr_event_class('TaskPriorityChangeEvent', { previousPriority: [null, (v) => toPriority(v, "Failed to construct 'TaskPriorityChangeEvent': "), true] }, W);

  // --- Queues: one for each priority, and before it one for what goes on after scheduler.yield() ---
  // A task is { order, signal, priority, rank, goesOn, run }; one that was taken out stays in its queue without `run`
  const queues = Array.from({ length: 6 }, () => ({ list: [], head: 0 }));
  let order = 0, timer = 0;
  const rankOf = (task) => priorities.indexOf(task.signal ? signals.get(task.signal).priority : task.priority) * 2 + (task.goesOn ? 1 : 0);
  const add = (task) => {
    const q = queues[task.rank = rankOf(task)], list = q.list;
    let at = list.length;
    if (at > q.head && list[at - 1].order > task.order) { // only after a change of its priority
      let low = q.head;
      while (low < at) { const mid = (low + at) >> 1; if (list[mid].order < task.order) low = mid + 1; else at = mid; }
    }
    if (at === list.length) list.push(task); else list.splice(at, 0, task);
  };
  const wake = () => { if (!timer) timer = _sys.setTimeout(next, 0); };
  const drop = (task) => {
    const run = task.run;
    task.run = null;
    if (task.signal) signals.get(task.signal).tasks.delete(task);
    return run;
  };
  function move(task) {
    if (!task.run || task.rank < 0) return;
    const q = queues[task.rank], at = q.list.indexOf(task, q.head);
    if (at >= 0) q.list.splice(at, 1);
    add(task);
  }
  function next() {
    timer = 0;
    for (let rank = 5; rank >= 0; --rank) {
      const q = queues[rank];
      while (q.head < q.list.length) {
        const task = q.list[q.head];
        q.list[q.head++] = null;
        if (q.head === q.list.length) { q.list = []; q.head = 0; } else if (q.head > 1024 && q.head * 2 > q.list.length) { q.list = q.list.slice(q.head); q.head = 0; }
        if (!task.run) continue;
        wake(); // the next one, or the end of what this one started
        const run = drop(task), before = _H.__brwsr_task(numberOf(task));
        try { run(); } finally { _H.__brwsr_task(before); }
        return;
      }
    }
  }
  // Promises carry the number of the task on; it stands for its signal and its priority
  const byNumber = new Map(), bySignal = new WeakMap(), most = 2 ** 21 - 1;
  let last = 0;
  const gone = new G.FinalizationRegistry((numbers) => { for (const n of numbers) byNumber.delete(n); });
  const numberFor = (numbers, key, state) => {
    if (numbers[key]) return numbers[key];
    if (byNumber.size >= most) return 0;
    do last = last % most + 1; while (byNumber.has(last));
    byNumber.set(last, state);
    return numbers[key] = last;
  };
  const plain = {};
  const numberOf = (task) => {
    const { abort, signal, priority } = task, key = signal ? 'signal' : priority;
    if (!abort) return numberFor(plain, key, { priority });
    let all = bySignal.get(abort);
    if (!all) { bySignal.set(abort, all = { numbers: {}, list: [] }); gone.register(abort, all.list); }
    const known = all.numbers[key], n = numberFor(all.numbers, key, { priority, abort: new G.WeakRef(abort), follows: !!signal });
    if (!known && n) all.list.push(n);
    return n;
  };
  const stateOf = (n) => {
    const s = n ? byNumber.get(n) : null;
    if (!s) return null;
    const abort = s.abort ? s.abort.deref() || null : null;
    return { abort, signal: s.follows ? abort : null, priority: s.priority };
  };
  const put = (task, abort) => {
    task.order = ++order;
    task.rank = -1;
    if (task.signal) signals.get(task.signal).tasks.add(task);
    if (abort) abort.addEventListener('abort', task.onabort = () => { if (task.run) drop(task); task.reject(abort.reason); }, { once: true });
  };

  class Scheduler {
    constructor(...given) { if (given[0] !== secret) throw new TypeError("Failed to construct 'Scheduler': Illegal constructor"); }
    postTask(callback, options = undefined) {
      const where = "Failed to execute 'postTask' on 'Scheduler': ";
      return new Promise((resolve, reject) => {
        if (!(this instanceof Scheduler)) throw new TypeError('Illegal invocation');
        if (typeof callback !== 'function') throw new TypeError(where + (arguments.length ? "parameter 1 is not of type 'Function'." : '1 argument required, but only 0 present.'));
        const o = dictionary(options, where, 'SchedulerPostTaskOptions');
        const wait = o.delay === undefined ? 0 : Math.trunc(Number(o.delay));
        if (!(wait >= 0 && wait <= Number.MAX_SAFE_INTEGER)) throw new TypeError(where + "Failed to read the 'delay' property from 'SchedulerPostTaskOptions': Value is outside the 'unsigned long long' value range.");
        const fixed = o.priority === undefined ? null : toPriority(o.priority, where + "Failed to read the 'priority' property from 'SchedulerPostTaskOptions': "), abort = o.signal === undefined ? null : o.signal;
        if (o.signal !== undefined && !(abort instanceof G.AbortSignal)) throw new TypeError(where + "Failed to read the 'signal' property from 'SchedulerPostTaskOptions': Failed to convert value to 'AbortSignal'.");
        if (abort && abort.aborted) { reject(abort.reason); return; }
        const task = { order: 0, rank: -1, goesOn: false, abort, reject, signal: !fixed && signals.has(abort) ? abort : null, priority: fixed || 'user-visible', run: null, onabort: null };
        task.run = () => {
          try { resolve(callback()); } catch (e) { reject(e); }
          if (abort) abort.removeEventListener('abort', task.onabort);
        };
        put(task, abort);
        if (wait) _sys.setTimeout(() => { if (task.run) { task.order = ++order; add(task); wake(); } }, wait);
        else { add(task); wake(); }
      });
    }
    // What follows keeps the priority and the signal of the task that it is part of
    yield() {
      return new Promise((resolve, reject) => {
        if (!(this instanceof Scheduler)) throw new TypeError('Illegal invocation');
        const from = stateOf(_H.__brwsr_task()), abort = from ? from.abort : null;
        if (abort && abort.aborted) { reject(abort.reason); return; }
        const task = { order: 0, rank: -1, goesOn: true, abort, reject, signal: from ? from.signal : null, priority: from ? from.priority : 'user-visible', run: null, onabort: null };
        task.run = () => { if (abort) abort.removeEventListener('abort', task.onabort); resolve(); };
        put(task, abort);
        add(task);
        wake();
      });
    }
  }
  for (const [C, names] of [[Scheduler, ['postTask', 'yield']], [TaskController, ['setPriority']], [TaskSignal, ['priority']]])
    for (const name of names) Object.defineProperty(C.prototype, name, { enumerable: true });
  Object.defineProperty(TaskSignal, 'any', { enumerable: true });
  Object.assign(W, { Scheduler, TaskController, TaskSignal });
  W.scheduler = new Scheduler(secret);
  }, {}, ['scheduler']);
})(globalThis, this);
)JS"
