// The Viewer's event view: "when X came, what happened around it?". On the left the lines that match a query; on
// the right every line within ±T ms or ±N lines of the chosen one, with each line's distance from it in ms. In All
// mode the right side has the surroundings of every match, overlapping ones joined. The surroundings are not
// filtered unless "Apply the main filters" is ticked. Written for Firefox 75, as app.js.
(function () {
    'use strict';

    var V = window.GozViewer;
    var ui = V.ui;
    var el = ui.el;
    var button = ui.button;
    var setText = ui.setText;
    var clear = ui.clear;
    var rowHeight = ui.rowHeight;
    var overscan = 10;
    var sliceLines = 100000;
    var fieldNames = {line: 'line', message: 'message', service: 'service', source: 'source', tag: 'tag',
                      key: 'key', keyName: 'key (Name)', level: 'level'};

    // ---- A list that draws only the rows in sight ----

    function VList(container, fill) {
        this.box = el('div', 'vlist');
        this.box.tabIndex = 0;
        this.spacer = this.box.appendChild(el('div', 'spacer'));
        this.items = [];
        this.pool = [];
        this.fill = fill;
        container.appendChild(this.box);
        var self = this;
        this.box.addEventListener('scroll', function () {
            self.draw(false);
        });
    }

    VList.prototype.set = function (items) {
        this.items = items;
        this.draw(true);
    };

    VList.prototype.draw = function (force) {
        var count = this.items.length;
        this.spacer.style.height = (count * rowHeight) + 'px';
        var first = Math.max(0, Math.floor(this.box.scrollTop / rowHeight) - overscan);
        var last = Math.min(count, Math.ceil((this.box.scrollTop + this.box.clientHeight) / rowHeight) + overscan);
        var needed = Math.max(0, last - first);
        while (this.pool.length < needed) {
            var row = el('div', 'vrow');
            row.cells = {};
            ['d', 't', 's', 'l', 'o', 'g', 'm'].forEach(function (key) {
                row.cells[key] = row.appendChild(el('span', key));
            });
            row.index = -1;
            this.spacer.appendChild(row);
            this.pool.push(row);
        }
        for (var i = 0; i < this.pool.length; i += 1) {
            var row2 = this.pool[i];
            if (i < needed) {
                var index = first + i;
                if (force || row2.index !== index || row2.hidden) {
                    this.fill(row2, index);
                    row2.index = index;
                }
                row2.hidden = false;
                row2.style.top = (index * rowHeight) + 'px';
            } else {
                row2.hidden = true;
                row2.index = -1;
            }
        }
    };

    // Puts the row of index in sight.
    VList.prototype.show = function (index) {
        var top = index * rowHeight;
        if (top < this.box.scrollTop || top + rowHeight > this.box.scrollTop + this.box.clientHeight) {
            this.box.scrollTop = Math.max(0, top - this.box.clientHeight / 2);
        }
        this.draw(true);
    };

    VList.prototype.indexAt = function (target) {
        while (target && target !== this.box) {
            if (target.index !== undefined && target.classList && target.classList.contains('vrow')) {
                return target.index;
            }
            target = target.parentNode;
        }
        return -1;
    };

    // ---- The view's parts ----

    var view = el('div', 'viewer-events');
    view.hidden = true;
    view.innerHTML =
        '<div class="events-query">' +
        '<strong>When</strong><select class="q-field"></select><input type="text" class="q-key" ' +
        'placeholder="key"><select class="q-op"></select><input type="text" class="q-value" placeholder="value">' +
        '<button type="button" class="small q-find">Find</button>' +
        '<span>around it</span><span>±</span><input type="number" class="q-amount" min="1">' +
        '<select class="q-span"><option value="ms">ms</option><option value="lines">lines</option></select>' +
        '<label><input type="checkbox" class="q-all"> All matches</label>' +
        '<label><input type="checkbox" class="q-filters"> Apply the main filters</label>' +
        '<button type="button" class="small q-close">Back to the list</button>' +
        '</div>' +
        '<p class="note q-problem failed" hidden></p>' +
        '<div class="events-lists">' +
        '<div class="events-side matches"><h3><span class="m-title">Matches</span>' +
        '<button type="button" class="small m-up" title="The match before">▲</button>' +
        '<button type="button" class="small m-down" title="The next match">▼</button></h3>' +
        '<div class="viewer-list-wrap m-wrap"></div></div>' +
        '<div class="events-side context"><h3><span class="c-title">Around the match</span></h3>' +
        '<div class="list-head vrow c-head"></div>' +
        '<div class="viewer-list-wrap c-wrap"></div></div>' +
        '</div>';
    ui.main.appendChild(view);

    var qField = view.querySelector('.q-field');
    var qKey = view.querySelector('.q-key');
    var qOp = view.querySelector('.q-op');
    var qValue = view.querySelector('.q-value');
    var qFind = view.querySelector('.q-find');
    var qAmount = view.querySelector('.q-amount');
    var qSpan = view.querySelector('.q-span');
    var qAll = view.querySelector('.q-all');
    var qFilters = view.querySelector('.q-filters');
    var qClose = view.querySelector('.q-close');
    var qProblem = view.querySelector('.q-problem');
    var mTitle = view.querySelector('.m-title');
    var cTitle = view.querySelector('.c-title');
    var cHead = view.querySelector('.c-head');

    V.fields.forEach(function (name) {
        var option = el('option', '', fieldNames[name]);
        option.value = name;
        qField.appendChild(option);
    });
    V.operators.forEach(function (name) {
        var option = el('option', '', name);
        option.value = name;
        qOp.appendChild(option);
    });
    cHead.style.position = 'static';
    cHead.appendChild(el('span', 'd', 'Diff ms'));
    ui.fillHead(cHead);

    // ---- State ----

    var matches = [];
    var current = -1;
    // The context: seqs, and the ones a gap comes before.
    var context = [];
    var gapBefore = new Set();
    var anchorTimeUs = 0;
    var scanned = 0;
    var scanToken = 0;
    var cQuery = null;
    var open = false;

    function store() {
        return ui.store();
    }

    function events() {
        return ui.state().events;
    }

    function fillRowCells(row, seq, extraClass) {
        var s = store();
        var level = s.level(seq);
        row.className = 'vrow' + (level === '' ? '' : ' lv-' + level.toLowerCase()) + (extraClass || '');
        var service = s.service(seq);
        var cells = row.cells;
        setText(cells.t, V.clockText(s.time(seq)));
        setText(cells.s, ui.serviceLabel(service));
        cells.s.className = 's svc-' + ui.colourIndex(service);
        setText(cells.l, level);
        setText(cells.o, s.source(seq));
        setText(cells.g, s.tagPath(seq));
        setText(cells.m, s.message(seq));
    }

    var matchList = new VList(view.querySelector('.m-wrap'), function (row, index) {
        var seq = matches[index];
        fillRowCells(row, seq, index === current ? ' selected' : '');
        row.cells.d.hidden = true;
    });

    var contextList = new VList(view.querySelector('.c-wrap'), function (row, index) {
        var seq = context[index];
        var isMatch = current >= 0 && seq === matches[current];
        var anchor = isMatch || (events().all && matchSet.has(seq));
        fillRowCells(row, seq, (anchor ? ' anchor' : '') + (isMatch ? ' selected' : ''));
        row.style.borderTop = gapBefore.has(seq) ? '1px dashed #555' : '';
        row.cells.d.hidden = false;
        var diff = (store().time(seq) - anchorTimeUs) / 1000;
        setText(row.cells.d, (diff > 0 ? '+' : '') + diff.toFixed(3));
    });

    var matchSet = new Set();

    // ---- The query ----

    function showQuery() {
        var e = events();
        qField.value = e.field;
        qKey.value = e.key;
        qKey.hidden = e.field !== 'key' && e.field !== 'keyName';
        qOp.value = e.op;
        qValue.value = e.value;
        qSpan.value = e.span;
        qAmount.value = String(e.span === 'ms' ? e.ms : e.lines);
        qAll.checked = e.all;
        qFilters.checked = e.applyFilters;
    }

    function readQuery() {
        var e = events();
        e.field = qField.value;
        e.key = qKey.value.trim();
        e.op = qOp.value;
        e.value = qValue.value;
        e.span = qSpan.value;
        var amount = Math.max(1, Math.floor(Number(qAmount.value) || 1));
        if (e.span === 'ms') {
            e.ms = amount;
        } else {
            e.lines = amount;
        }
        e.all = qAll.checked;
        e.applyFilters = qFilters.checked;
        qKey.hidden = e.field !== 'key' && e.field !== 'keyName';
        ui.eventsChanged();
    }

    function compileQuery() {
        var e = events();
        var compiled = V.compileCondition({field: e.field, key: e.key, op: e.op, value: e.value});
        setText(qProblem, compiled.problem);
        qProblem.hidden = compiled.problem === '';
        return compiled.test;
    }

    function passes(seq) {
        return !events().applyFilters || ui.compiled().visible(seq);
    }

    // Finds the matches again, in slices, then keeps the chosen one if it is still there.
    function findMatches(keep) {
        scanToken += 1;
        var token = scanToken;
        cQuery = compileQuery();
        matches = [];
        matchSet = new Set();
        current = -1;
        var s = store();
        scanned = s.oldest();
        function step() {
            if (token !== scanToken || cQuery === null) {
                showMatches();
                return;
            }
            var end = Math.min(s.next, scanned + sliceLines);
            for (var seq = scanned; seq < end; seq += 1) {
                if (cQuery(s, seq) && passes(seq)) {
                    matches.push(seq);
                    matchSet.add(seq);
                }
            }
            scanned = end;
            if (end < s.next) {
                setText(mTitle, 'Matches: looking...');
                window.setTimeout(step, 0);
                return;
            }
            var at = keep >= 0 ? matches.indexOf(keep) : -1;
            current = at >= 0 ? at : (matches.length > 0 ? matches.length - 1 : -1);
            showMatches();
            showContext();
            if (current >= 0) {
                matchList.show(current);
            }
        }
        step();
    }

    // New lines join the matches; lines that left the store leave them.
    function followStore() {
        if (!open || cQuery === null) {
            return;
        }
        var s = store();
        var oldest = s.oldest();
        var dropped = 0;
        while (dropped < matches.length && matches[dropped] < oldest) {
            matchSet.delete(matches[dropped]);
            dropped += 1;
        }
        if (dropped > 0) {
            matches.splice(0, dropped);
            current = Math.max(-1, current - dropped);
        }
        var added = false;
        for (var seq = Math.max(scanned, oldest); seq < s.next; seq += 1) {
            if (cQuery(s, seq) && passes(seq)) {
                matches.push(seq);
                matchSet.add(seq);
                added = true;
            }
        }
        scanned = s.next;
        if (added || dropped > 0) {
            if (current < 0 && matches.length > 0) {
                current = matches.length - 1;
                showContext();
            }
            showMatches();
        }
    }

    window.setInterval(followStore, 1000);

    function showMatches() {
        setText(mTitle, matches.length === 0 ? 'No match' : (current + 1).toLocaleString() + ' of ' +
            ui.plural(matches.length, 'match', 'matches'));
        matchList.set(matches);
    }

    // ---- The surroundings ----

    function firstAtOrAfter(s, timeUs) {
        var before = s.lastAtOrBefore(timeUs - 1, s.oldest(), s.next - 1);
        return before < 0 ? s.oldest() : before + 1;
    }

    // [from, to] of one match, in seqs.
    function rangeOf(seq) {
        var s = store();
        var e = events();
        if (e.span === 'ms') {
            var t = s.time(seq);
            var from = firstAtOrAfter(s, t - e.ms * 1000);
            var to = s.lastAtOrBefore(t + e.ms * 1000, s.oldest(), s.next - 1);
            return [Math.min(from, seq), Math.max(to, seq)];
        }
        var low = seq;
        var high = seq;
        var oldest = s.oldest();
        for (var n = 0; n < e.lines && low > oldest; low -= 1) {
            if (passes(low - 1)) {
                n += 1;
            }
        }
        for (var m = 0; m < e.lines && high < s.next - 1; high += 1) {
            if (passes(high + 1)) {
                m += 1;
            }
        }
        return [low, high];
    }

    function showContext() {
        var e = events();
        context = [];
        gapBefore = new Set();
        if (current < 0) {
            anchorTimeUs = 0;
            setText(cTitle, 'Around the match');
            contextList.set(context);
            return;
        }
        var s = store();
        var anchor = matches[current];
        anchorTimeUs = s.time(anchor);
        var ranges = e.all ? matches.map(rangeOf) : [rangeOf(anchor)];
        var last = -1;
        ranges.forEach(function (range) {
            var from = Math.max(range[0], last + 1);
            var first = true;
            for (var seq = from; seq <= range[1]; seq += 1) {
                if (passes(seq)) {
                    if (first && context.length > 0 && from > last + 1) {
                        gapBefore.add(seq);
                    }
                    first = false;
                    context.push(seq);
                }
            }
            last = Math.max(last, range[1]);
        });
        setText(cTitle, (e.all ? 'Around every match' : 'Around the match') + ': ±' +
            (e.span === 'ms' ? e.ms + ' ms' : ui.plural(e.lines, 'line', 'lines')) + ', ' +
            ui.plural(context.length, 'line', 'lines') + (e.applyFilters ? ', filtered' : ', not filtered'));
        contextList.set(context);
        var at = context.indexOf(anchor);
        if (at >= 0) {
            contextList.show(at);
        }
    }

    function choose(index) {
        if (index < 0 || index >= matches.length) {
            return;
        }
        current = index;
        showMatches();
        matchList.show(current);
        showContext();
    }

    // ---- Events ----

    qFind.addEventListener('click', function () {
        readQuery();
        findMatches(-1);
    });
    qValue.addEventListener('keydown', function (event) {
        if (event.key === 'Enter') {
            qFind.click();
        }
    });
    [qField, qOp].forEach(function (control) {
        control.addEventListener('change', readQuery);
    });
    [qAmount, qSpan, qAll, qFilters].forEach(function (control) {
        control.addEventListener('change', function () {
            readQuery();
            showQuery();
            if (control === qFilters) {
                findMatches(current >= 0 ? matches[current] : -1);
            } else {
                showContext();
            }
        });
    });

    view.querySelector('.m-up').addEventListener('click', function () {
        choose(current - 1);
    });
    view.querySelector('.m-down').addEventListener('click', function () {
        choose(current + 1);
    });

    matchList.box.addEventListener('mousedown', function (event) {
        choose(matchList.indexAt(event.target));
    });
    matchList.box.addEventListener('keydown', function (event) {
        if (event.key === 'ArrowDown') {
            event.preventDefault();
            choose(Math.min(matches.length - 1, current + 1));
        } else if (event.key === 'ArrowUp') {
            event.preventDefault();
            choose(Math.max(0, current - 1));
        }
    });

    // A double click on a line around the match shows it in the main list.
    contextList.box.addEventListener('dblclick', function (event) {
        var index = contextList.indexAt(event.target);
        if (index < 0) {
            return;
        }
        var seq = context[index];
        close();
        if (!ui.reveal(seq)) {
            ui.say('That line is hidden by the main filters, so it is not in the list.');
        }
    });

    [matchList, contextList].forEach(function (vlist, which) {
        vlist.box.addEventListener('contextmenu', function (event) {
            var index = vlist.indexAt(event.target);
            if (index < 0) {
                return;
            }
            event.preventDefault();
            ui.showMenu(which === 0 ? matches[index] : context[index], event.clientX, event.clientY);
        });
    });

    function close() {
        open = false;
        view.hidden = true;
        ui.showList();
    }

    qClose.addEventListener('click', close);

    // Opens the event view; with a line, that line becomes the match, found by its message when the query does
    // not find it.
    ui.openEvents = function (seq) {
        open = true;
        ui.hideList();
        view.hidden = false;
        var s = store();
        var e = events();
        if (seq >= 0 && s.has(seq)) {
            var query = V.compileCondition({field: e.field, key: e.key, op: e.op, value: e.value}).test;
            if (e.value === '' || query === null || !query(s, seq)) {
                e.field = 'message';
                e.key = '';
                e.op = '=';
                e.value = s.message(seq);
                ui.eventsChanged();
            }
        }
        showQuery();
        findMatches(seq);
        window.setTimeout(function () {
            matchList.draw(true);
            contextList.draw(true);
        }, 0);
    };

    ui.stateChanged = function () {
        if (!open) {
            return;
        }
        showQuery();
        if (events().applyFilters) {
            findMatches(current >= 0 ? matches[current] : -1);
        } else {
            showMatches();
            contextList.draw(true);
        }
    };

    ui.storeChanged = function () {
        matches = [];
        matchSet = new Set();
        context = [];
        current = -1;
        scanned = 0;
        if (open) {
            findMatches(-1);
        }
    };

    window.addEventListener('resize', function () {
        if (open) {
            matchList.draw(false);
            contextList.draw(false);
        }
    });
}());
