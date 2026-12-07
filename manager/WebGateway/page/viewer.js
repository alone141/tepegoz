// The Viewer view: the logs of several services and of the manager, merged by the journal's time, with panels,
// rules and a search to narrow them, a right-click menu, profiles, and files opened from disk. The logic is in
// viewer-core.js; the event view in viewer-events.js. Written for Firefox 75, as app.js.
// Lines are read through the gateway's api/journal?kind=services once a second, up to 10,000 at a time, and at once
// again when an answer was full, so a reader that fell behind catches up without losing lines.
(function () {
    'use strict';

    var V = window.GozViewer;

    var rowHeight = 20;
    var overscan = 12;
    var pollMs = 1000;
    var maxRead = 10000;
    // Lines worked through at a time when the filters change, so the page stays responsive.
    var sliceLines = 100000;
    var panelEveryMs = 1000;
    var managerName = 'pm';
    var managerLabel = 'tepegoz';
    var serviceColours = 10;
    var highlightColours = ['#4a3f00', '#00384f', '#3f0050', '#003f1a', '#4f1a00', '#26304f'];
    // A list taller than this many pixels is more than some browsers can scroll.
    var maxCapacity = 700000;
    var settingsKey = 'tepegoz.viewer.settings';
    var profilesKey = 'tepegoz.viewer.profiles';
    var lastProfileKey = 'tepegoz.viewer.profile';
    var noProfile = '';

    // ---- Browser storage, which may be missing or refused ----

    function load(key, fallback) {
        try {
            var text = window.localStorage.getItem(key);
            return text === null ? fallback : JSON.parse(text);
        } catch (e) {
            return fallback;
        }
    }

    function save(key, value) {
        try {
            window.localStorage.setItem(key, JSON.stringify(value));
            return true;
        } catch (e) {
            return false;
        }
    }

    function defaultSettings() {
        return {capacity: 500000, startLines: 10000, header: '', groups: 'level source tags message',
                read: {all: true, names: []}};
    }

    function readSettings() {
        var stored = load(settingsKey, null);
        var settings = defaultSettings();
        if (stored && typeof stored === 'object') {
            if (typeof stored.capacity === 'number') {
                settings.capacity = Math.max(1000, Math.min(maxCapacity, Math.floor(stored.capacity)));
            }
            if (typeof stored.startLines === 'number') {
                settings.startLines = Math.max(0, Math.min(maxRead, Math.floor(stored.startLines)));
            }
            settings.header = typeof stored.header === 'string' ? stored.header : '';
            settings.groups = typeof stored.groups === 'string' && stored.groups.trim() !== '' ?
                stored.groups : settings.groups;
            if (stored.read && typeof stored.read === 'object') {
                settings.read.all = stored.read.all !== false;
                settings.read.names = Array.isArray(stored.read.names) ? stored.read.names.filter(function (name) {
                    return typeof name === 'string';
                }) : [];
            }
        }
        return settings;
    }

    // ---- Small helpers ----

    function el(tag, className, text) {
        var node = document.createElement(tag);
        if (className) {
            node.className = className;
        }
        if (text !== undefined) {
            node.textContent = text;
        }
        return node;
    }

    function button(text, className, onClick) {
        var node = el('button', className || 'small', text);
        node.type = 'button';
        node.addEventListener('click', onClick);
        return node;
    }

    function setText(node, text) {
        if (node.textContent !== text) {
            node.textContent = text;
        }
    }

    function clear(node) {
        while (node.firstChild) {
            node.removeChild(node.firstChild);
        }
    }

    function plural(count, one, many) {
        return count.toLocaleString() + ' ' + (count === 1 ? one : many);
    }

    function serviceLabel(name) {
        return name === managerName ? managerLabel : name;
    }

    function colourIndex(name) {
        var hash = 0;
        for (var i = 0; i < name.length; i += 1) {
            hash = (hash * 31 + name.charCodeAt(i)) % 1000003;
        }
        return hash % serviceColours;
    }

    // Plain HTTP on another machine has no clipboard API; the old way works there after a click.
    function copyText(text) {
        if (navigator.clipboard && window.isSecureContext) {
            navigator.clipboard.writeText(text).catch(function () {
                copyByCommand(text);
            });
            return;
        }
        copyByCommand(text);
    }

    function copyByCommand(text) {
        var area = el('textarea');
        area.value = text;
        area.style.position = 'fixed';
        area.style.opacity = '0';
        document.body.appendChild(area);
        area.select();
        try {
            document.execCommand('copy');
        } catch (e) {
            // Nothing more can be done.
        }
        document.body.removeChild(area);
    }

    function download(name, text) {
        var link = el('a');
        link.href = URL.createObjectURL(new Blob([text], {type: 'application/json'}));
        link.download = name;
        document.body.appendChild(link);
        link.click();
        document.body.removeChild(link);
        window.setTimeout(function () {
            URL.revokeObjectURL(link.href);
        }, 1000);
    }

    function pickFile(accept, take) {
        var input = el('input');
        input.type = 'file';
        input.accept = accept;
        input.addEventListener('change', function () {
            if (input.files && input.files.length > 0) {
                var file = input.files[0];
                var reader = new FileReader();
                reader.onload = function () {
                    take(file.name, String(reader.result), file.lastModified);
                };
                reader.readAsText(file);
            }
        });
        input.click();
    }

    // ---- The view's parts ----

    var element = el('section', 'view viewer');
    element.innerHTML =
        '<div class="viewer-bar">' +
        '<div class="group source-group"><span class="live-dot"></span><span class="source-text"></span></div>' +
        '<div class="group"><button type="button" class="small read-button">Services...</button>' +
        '<button type="button" class="small pause-button">Pause</button>' +
        '<button type="button" class="small open-button">Open file...</button>' +
        '<button type="button" class="small live-button" hidden>Back to live</button></div>' +
        '<div class="group"><input type="text" class="search-box" placeholder="Search the lines, or /regex/" ' +
        'aria-label="Search">' +
        '<button type="button" class="small mode-filter on" title="Hide the lines the search does not find">' +
        'Filter</button>' +
        '<button type="button" class="small mode-find" title="Only mark what it finds; Enter goes to the next">' +
        'Find</button></div>' +
        '<label class="group exempt-group" title="Lines at this level or above stay shown; only a Hide rule ' +
        'hides them"><input type="checkbox" class="exempt-box"> <select class="exempt-level"></select>' +
        '<span>and above always shown</span></label>' +
        '<div class="group"><button type="button" class="small events-button">Event view</button></div>' +
        '<div class="group profile-group"><span>Profile</span><select class="profile-select"></select>' +
        '<span class="dirty" hidden title="Changed since it was saved">*</span>' +
        '<button type="button" class="small save-button">Save</button>' +
        '<button type="button" class="small save-as-button">Save as...</button>' +
        '<button type="button" class="small delete-button">Delete</button>' +
        '<button type="button" class="small export-button" title="Save the profile to a file">Export</button>' +
        '<button type="button" class="small import-button" title="Load a profile from a file">Import</button>' +
        '</div>' +
        '<span class="status" role="status"></span>' +
        '</div>' +
        '<div class="viewer-body">' +
        '<aside class="viewer-panels"></aside>' +
        '<div class="viewer-main">' +
        '<div class="list-head"></div>' +
        '<div class="viewer-list-wrap">' +
        '<div class="vlist" tabindex="0"><div class="spacer"></div></div>' +
        '<p class="list-empty" hidden></p>' +
        '<button type="button" class="small back-to-end" hidden>Back to the end</button>' +
        '</div>' +
        '<div class="viewer-detail" hidden></div>' +
        '</div>' +
        '</div>';

    var bar = element.querySelector('.viewer-bar');
    var liveDot = bar.querySelector('.live-dot');
    var sourceText = bar.querySelector('.source-text');
    var readButton = bar.querySelector('.read-button');
    var pauseButton = bar.querySelector('.pause-button');
    var openButton = bar.querySelector('.open-button');
    var liveButton = bar.querySelector('.live-button');
    var searchBox = bar.querySelector('.search-box');
    var modeFilter = bar.querySelector('.mode-filter');
    var modeFind = bar.querySelector('.mode-find');
    var exemptBox = bar.querySelector('.exempt-box');
    var exemptLevel = bar.querySelector('.exempt-level');
    var eventsButton = bar.querySelector('.events-button');
    var profileSelect = bar.querySelector('.profile-select');
    var dirtyMark = bar.querySelector('.dirty');
    var saveButton = bar.querySelector('.save-button');
    var saveAsButton = bar.querySelector('.save-as-button');
    var deleteButton = bar.querySelector('.delete-button');
    var exportButton = bar.querySelector('.export-button');
    var importButton = bar.querySelector('.import-button');
    var statusText = bar.querySelector('.status');
    var panels = element.querySelector('.viewer-panels');
    var main = element.querySelector('.viewer-main');
    var listHead = element.querySelector('.list-head');
    var listWrap = element.querySelector('.viewer-list-wrap');
    var list = element.querySelector('.vlist');
    var spacer = list.querySelector('.spacer');
    var listEmpty = element.querySelector('.list-empty');
    var backToEnd = element.querySelector('.back-to-end');
    var detail = element.querySelector('.viewer-detail');

    V.levelOrder.slice(1).forEach(function (level) {
        var option = el('option', '', level);
        option.value = level;
        exemptLevel.appendChild(option);
    });

    // The columns: time, service, level, source, tags, message.
    function fillHead(row) {
        [['t', 'Time'], ['s', 'Service'], ['l', 'Level'], ['o', 'Source'], ['g', 'Tags'], ['m', 'Message']]
            .forEach(function (column) {
                row.appendChild(el('span', column[0], column[1]));
            });
    }
    listHead.className = 'list-head vrow';
    listHead.style.position = 'static';
    fillHead(listHead);

    // ---- State ----

    var settings = readSettings();
    var parser = V.makeParser(parserSettings()).parser || V.makeParser(null).parser;
    var store = new V.Store(settings.capacity);
    var state = V.defaultState();
    var compiled = V.compileView(store, state);
    var profileName = noProfile;
    var savedText = V.profileText(state);

    function parserSettings() {
        if (settings.header.trim() === '') {
            return null;
        }
        return {header: settings.header, groups: settings.groups.trim().split(/[\s,]+/)};
    }

    // The seqs of the shown lines, oldest first: a buffer that the start moves along as old lines leave.
    var shown = newShown();

    function shownLength() {
        return shown.end - shown.start;
    }

    function shownAt(index) {
        return shown.buffer[shown.start + index];
    }

    // When the buffer is full, the lines that left the store go first, then the rest moves to the front; a buffer
    // still full grows, which only happens when every line in the store is shown and more are on their way.
    function shownPush(seq) {
        if (shown.end === shown.buffer.length) {
            shownDropOld();
            if (shown.start > 0) {
                shown.buffer.copyWithin(0, shown.start, shown.end);
                shown.end -= shown.start;
                shown.start = 0;
            }
            if (shown.end === shown.buffer.length) {
                var bigger = new Float64Array(Math.ceil(shown.buffer.length * 1.5) + 1024);
                bigger.set(shown.buffer.subarray(0, shown.end));
                shown.buffer = bigger;
            }
        }
        shown.buffer[shown.end] = seq;
        shown.end += 1;
    }

    // Shown lines that left the store leave the list; shown.dropped counts them all.
    function shownDropOld() {
        var oldest = store.oldest();
        while (shown.start < shown.end && shown.buffer[shown.start] < oldest) {
            shown.start += 1;
            shown.dropped += 1;
        }
    }

    // Twice the store's size: at most the store's count is in use, so moving to the front frees at least half, and
    // happens once in that many lines rather than once per line.
    function newShown() {
        return {buffer: new Float64Array(2 * settings.capacity), start: 0, end: 0, dropped: 0};
    }

    // The place of seq among the shown lines, or -1.
    function shownIndexOf(seq) {
        var low = shown.start;
        var high = shown.end - 1;
        while (low <= high) {
            var middle = (low + high) >> 1;
            var value = shown.buffer[middle];
            if (value === seq) {
                return middle - shown.start;
            }
            if (value < seq) {
                low = middle + 1;
            } else {
                high = middle - 1;
            }
        }
        return -1;
    }

    // The first shown line at or after seq, as an index; the length when there is none.
    function shownIndexFrom(seq) {
        var low = shown.start;
        var high = shown.end;
        while (low < high) {
            var middle = (low + high) >> 1;
            if (shown.buffer[middle] < seq) {
                low = middle + 1;
            } else {
                high = middle;
            }
        }
        return low - shown.start;
    }

    var selected = -1;
    var following = true;
    var rebuild = {running: false, next: 0, token: 0};
    var started = false;

    // ---- Working out what is shown ----

    function rebuildShown() {
        rebuild.token += 1;
        var token = rebuild.token;
        shown.start = 0;
        shown.end = 0;
        rebuild.running = true;
        rebuild.next = store.oldest();
        function step() {
            if (token !== rebuild.token) {
                return;
            }
            rebuild.next = Math.max(rebuild.next, store.oldest());
            var end = Math.min(store.next, rebuild.next + sliceLines);
            for (var seq = rebuild.next; seq < end; seq += 1) {
                if (compiled.visible(seq)) {
                    shownPush(seq);
                }
            }
            rebuild.next = end;
            if (end < store.next) {
                showStatus();
                window.setTimeout(step, 0);
                return;
            }
            rebuild.running = false;
            shownDropOld();
            showStatus();
            render(true);
        }
        step();
    }

    // The state changed: what is shown is worked out again, and the profile may differ from the one saved.
    function stateChanged() {
        compiled = V.compileView(store, state);
        markDirty();
        showControls();
        renderPanels();
        rebuildShown();
        if (window.GozViewer.ui && window.GozViewer.ui.stateChanged) {
            window.GozViewer.ui.stateChanged();
        }
    }

    function addLines(entries) {
        var droppedBefore = shown.dropped;
        for (var i = 0; i < entries.length; i += 1) {
            var entry = entries[i];
            var text = typeof entry.message === 'string' ? entry.message : String(entry.text || '');
            var seq = store.add({
                timeUs: typeof entry.timeUs === 'number' ? entry.timeUs : 0,
                service: typeof entry.service === 'string' ? entry.service : '',
                pid: entry.pid,
                text: text
            }, parser.parse(text, entry.priority));
            if (!rebuild.running && compiled.visible(seq)) {
                shownPush(seq);
            }
        }
        shownDropOld();
        var dropped = shown.dropped - droppedBefore;
        if (dropped > 0 && !following) {
            // The lines in sight stay in sight while older ones leave above them.
            list.scrollTop = Math.max(0, list.scrollTop - dropped * rowHeight);
        }
        if (selected >= 0 && !store.has(selected)) {
            select(-1);
        }
        panelsDue = true;
        render(false);
        showStatus();
    }

    // ---- The list ----

    var pool = [];
    var renderDue = false;
    var forceRows = false;

    function render(force) {
        forceRows = forceRows || force;
        if (renderDue) {
            return;
        }
        renderDue = true;
        var draw = function () {
            renderDue = false;
            drawRows(forceRows);
            forceRows = false;
        };
        // A hidden page gets no animation frames; a timer keeps the list current there, at the browser's pace.
        if (document.hidden) {
            window.setTimeout(draw, 50);
        } else {
            window.requestAnimationFrame(draw);
        }
    }

    function fillRow(row, seq) {
        var position = store.position(seq);
        var level = store.levels.name(store.levelId[position]);
        var service = store.services.name(store.serviceId[position]);
        var className = 'vrow' + (level === '' ? '' : ' lv-' + level.toLowerCase());
        if (seq === selected) {
            className += ' selected';
        }
        if (compiled.found(seq)) {
            className += ' found';
        }
        row.className = className;
        var highlight = compiled.highlight(seq);
        row.style.background = highlight !== null && seq !== selected ?
            (highlight.colour || highlightColours[0]) : '';
        var cells = row.cells;
        setText(cells.t, V.clockText(store.timeUs[position]));
        setText(cells.s, serviceLabel(service));
        cells.s.className = 's svc-' + colourIndex(service);
        setText(cells.l, level);
        setText(cells.o, store.sources.name(store.sourceId[position]));
        setText(cells.g, store.tags.nodes[store.tagId[position]].path);
        setText(cells.m, store.message(seq));
        row.seq = seq;
    }

    function newRow() {
        var row = el('div', 'vrow');
        row.cells = {};
        ['t', 's', 'l', 'o', 'g', 'm'].forEach(function (key) {
            row.cells[key] = row.appendChild(el('span', key));
        });
        row.seq = -1;
        spacer.appendChild(row);
        return row;
    }

    function drawRows(force) {
        var count = shownLength();
        spacer.style.height = (count * rowHeight) + 'px';
        if (following && count > 0) {
            list.scrollTop = list.scrollHeight;
            autoTop = list.scrollTop;
        }
        var first = Math.max(0, Math.floor(list.scrollTop / rowHeight) - overscan);
        var last = Math.min(count, Math.ceil((list.scrollTop + list.clientHeight) / rowHeight) + overscan);
        var needed = Math.max(0, last - first);
        while (pool.length < needed) {
            pool.push(newRow());
        }
        for (var i = 0; i < pool.length; i += 1) {
            var row = pool[i];
            if (i < needed) {
                var index = first + i;
                var seq = shownAt(index);
                if (force || row.seq !== seq || row.hidden) {
                    fillRow(row, seq);
                }
                row.hidden = false;
                row.style.top = (index * rowHeight) + 'px';
            } else if (!row.hidden) {
                row.hidden = true;
                row.seq = -1;
            }
        }
        backToEnd.hidden = following || count === 0;
        var emptyText = '';
        if (count === 0 && !rebuild.running) {
            emptyText = store.count === 0 ? (reading.problem || 'No lines yet.') :
                'No line passes the filters. ' + plural(store.count, 'line is', 'lines are') + ' in the store.';
        }
        setText(listEmpty, emptyText);
        listEmpty.hidden = emptyText === '';
    }

    function atEnd() {
        return list.scrollHeight - list.scrollTop - list.clientHeight <= rowHeight / 2;
    }

    // Where the list last scrolled itself to the end. A scroll event from that is not the reader moving away, even
    // when more lines came in the meantime.
    var autoTop = -1;

    list.addEventListener('scroll', function () {
        if (!(following && Math.abs(list.scrollTop - autoTop) < 2)) {
            following = atEnd();
        }
        render(false);
    });

    backToEnd.addEventListener('click', function () {
        following = true;
        render(false);
    });

    function rowOf(target) {
        while (target && target !== list) {
            if (target.seq !== undefined && target.classList && target.classList.contains('vrow')) {
                return target;
            }
            target = target.parentNode;
        }
        return null;
    }

    function select(seq) {
        selected = seq;
        render(true);
        showDetail();
    }

    // Brings a shown line into sight and selects it; returns false when the filters hide it.
    function reveal(seq) {
        var index = shownIndexOf(seq);
        if (index < 0) {
            return false;
        }
        following = false;
        var top = index * rowHeight;
        if (top < list.scrollTop || top + rowHeight > list.scrollTop + list.clientHeight) {
            list.scrollTop = Math.max(0, top - list.clientHeight / 2);
        }
        select(seq);
        return true;
    }

    list.addEventListener('mousedown', function (event) {
        var row = rowOf(event.target);
        if (row !== null && row.seq >= 0) {
            select(row.seq);
        }
    });

    list.addEventListener('keydown', function (event) {
        var count = shownLength();
        if (count === 0) {
            return;
        }
        var index = selected >= 0 ? shownIndexOf(selected) : -1;
        var page = Math.max(1, Math.floor(list.clientHeight / rowHeight) - 1);
        var next = -1;
        if (event.key === 'ArrowDown') {
            next = index < 0 ? 0 : Math.min(count - 1, index + 1);
        } else if (event.key === 'ArrowUp') {
            next = index < 0 ? count - 1 : Math.max(0, index - 1);
        } else if (event.key === 'PageDown') {
            next = Math.min(count - 1, Math.max(0, index) + page);
        } else if (event.key === 'PageUp') {
            next = Math.max(0, index - page);
        } else if (event.key === 'Home') {
            next = 0;
        } else if (event.key === 'End') {
            next = count - 1;
        } else {
            return;
        }
        event.preventDefault();
        reveal(shownAt(next));
        if (next === count - 1 && event.key === 'End') {
            following = true;
        }
    });

    // ---- The detail pane ----

    function showDetail() {
        clear(detail);
        if (selected < 0 || !store.has(selected)) {
            detail.hidden = true;
            return;
        }
        var seq = selected;
        var head = el('div', 'detail-head');
        head.appendChild(el('h3', '', 'Line ' + (seq + 1).toLocaleString()));
        head.appendChild(button('Copy line', 'small', function () {
            copyText(store.line(seq));
        }));
        head.appendChild(button('Copy message', 'small', function () {
            copyText(store.message(seq));
        }));
        head.appendChild(button('Event view', 'small', function () {
            openEvents(seq);
        }));
        head.appendChild(button('Close', 'small', function () {
            select(-1);
        }));
        detail.appendChild(head);
        var table = el('table');
        function add(name, value, extra) {
            var row = el('tr');
            row.appendChild(el('th', '', name));
            var cell = el('td', '', value);
            if (extra) {
                cell.appendChild(el('span', 'name', ' (' + extra + ')'));
            }
            row.appendChild(cell);
            table.appendChild(row);
        }
        var position = store.position(seq);
        add('Time', V.dateText(store.timeUs[position]));
        add('Service', serviceLabel(store.service(seq)));
        add('PID', store.pid[position] > 0 ? String(store.pid[position]) : '-');
        add('Level', store.level(seq) || '-');
        add('Source', store.source(seq) || '-');
        add('Tags', store.tagPath(seq) || '-');
        store.pairList(seq).forEach(function (pair) {
            add(pair.key, pair.value, pair.name);
        });
        add('Message', store.message(seq));
        detail.appendChild(table);
        detail.appendChild(el('pre', '', store.line(seq)));
        detail.hidden = false;
    }

    // ---- The panels ----

    var panelsDue = true;
    var sourceFilter = '';
    var openPanels = {services: true, levels: true, sources: true, tags: true, rules: true, settings: false};

    function toggleHidden(kind, name, hide) {
        var list = state.hidden[kind];
        var at = list.indexOf(name);
        if (hide && at < 0) {
            list.push(name);
        } else if (!hide && at >= 0) {
            list.splice(at, 1);
        }
        stateChanged();
    }

    function panel(key, title, fill) {
        var details = el('details');
        details.open = openPanels[key];
        details.addEventListener('toggle', function () {
            openPanels[key] = details.open;
        });
        details.appendChild(el('summary', '', title));
        fill(details);
        panels.appendChild(details);
    }

    function itemRow(container, kind, name, label, count, depth) {
        var row = el('div', 'item' + (count === 0 ? ' zero' : ''));
        if (depth) {
            row.style.paddingLeft = (depth * 14) + 'px';
        }
        var box = el('input');
        box.type = 'checkbox';
        box.checked = state.hidden[kind].indexOf(name) < 0;
        var id = 'vp-' + kind + '-' + Math.random().toString(36).slice(2);
        box.id = id;
        box.addEventListener('change', function () {
            toggleHidden(kind, name, !box.checked);
        });
        var text = el('label', '', label);
        text.htmlFor = id;
        text.title = label;
        row.appendChild(box);
        row.appendChild(text);
        row.appendChild(el('span', 'count', count.toLocaleString()));
        container.appendChild(row);
    }

    function allNone(container, kind, names) {
        var tools = el('div', 'panel-tools');
        tools.appendChild(button('All', 'link', function () {
            state.hidden[kind] = state.hidden[kind].filter(function (name) {
                return names.indexOf(name) < 0;
            });
            stateChanged();
        }));
        tools.appendChild(button('None', 'link', function () {
            names.forEach(function (name) {
                if (state.hidden[kind].indexOf(name) < 0) {
                    state.hidden[kind].push(name);
                }
            });
            stateChanged();
        }));
        container.appendChild(tools);
    }

    function countOf(counts, id) {
        return id < counts.length ? counts[id] : 0;
    }

    function namesWithCounts(names, counts) {
        var entries = [];
        for (var id = 0; id < names.list.length; id += 1) {
            entries.push({name: names.list[id], count: countOf(counts, id)});
        }
        return entries;
    }

    function renderPanels() {
        panelsDue = false;
        var scroll = panels.scrollTop;
        var focusedSource = document.activeElement && document.activeElement.className === 'source-filter';
        clear(panels);

        panel('services', 'Services', function (box) {
            var entries = namesWithCounts(store.services, store.serviceCount).filter(function (entry) {
                return entry.name !== '' || entry.count > 0;
            });
            entries.sort(function (a, b) {
                return a.name === managerName ? -1 : b.name === managerName ? 1 : a.name < b.name ? -1 : 1;
            });
            allNone(box, 'services', entries.map(function (entry) {
                return entry.name;
            }));
            entries.forEach(function (entry) {
                itemRow(box, 'services', entry.name, entry.name === '' ? '(none)' : serviceLabel(entry.name),
                        entry.count, 0);
            });
            if (entries.length === 0) {
                box.appendChild(el('p', 'hint', 'No lines yet.'));
            }
        });

        panel('levels', 'Levels', function (box) {
            var entries = namesWithCounts(store.levels, store.levelCount).filter(function (entry) {
                return entry.name !== '' || entry.count > 0;
            });
            entries.sort(function (a, b) {
                var ra = V.levelRank(a.name);
                var rb = V.levelRank(b.name);
                return (rb === ra ? (a.name < b.name ? -1 : 1) : rb - ra);
            });
            allNone(box, 'levels', entries.map(function (entry) {
                return entry.name;
            }));
            entries.forEach(function (entry) {
                itemRow(box, 'levels', entry.name, entry.name === '' ? '(no level)' : entry.name, entry.count, 0);
            });
        });

        panel('sources', 'Sources', function (box) {
            var entries = namesWithCounts(store.sources, store.sourceCount).filter(function (entry) {
                return entry.name !== '' || entry.count > 0;
            });
            entries.sort(function (a, b) {
                return a.name < b.name ? -1 : 1;
            });
            var tools = el('div', 'panel-tools');
            var filter = el('input', 'source-filter');
            filter.type = 'text';
            filter.placeholder = 'Narrow the list';
            filter.value = sourceFilter;
            filter.addEventListener('input', function () {
                sourceFilter = filter.value;
                renderPanels();
            });
            tools.appendChild(filter);
            box.appendChild(tools);
            var lower = sourceFilter.toLowerCase();
            var listed = entries.filter(function (entry) {
                return lower === '' || entry.name.toLowerCase().indexOf(lower) >= 0;
            });
            allNone(box, 'sources', listed.map(function (entry) {
                return entry.name;
            }));
            listed.forEach(function (entry) {
                itemRow(box, 'sources', entry.name, entry.name === '' ? '(no source)' : entry.name, entry.count, 0);
            });
            if (focusedSource) {
                window.setTimeout(function () {
                    filter.focus();
                    filter.setSelectionRange(filter.value.length, filter.value.length);
                }, 0);
            }
        });

        panel('tags', 'Tags', function (box) {
            var nodes = store.tags.nodes;
            var paths = [''];
            var inChildren = 0;
            nodes[0].children.forEach(function (child) {
                inChildren += countOf(store.tagCount, child);
            });
            function walk(node, depth) {
                var children = nodes[node].children.slice().sort(function (a, b) {
                    return nodes[a].label < nodes[b].label ? -1 : 1;
                });
                children.forEach(function (child) {
                    paths.push(nodes[child].path);
                    itemRow(box, 'tags', nodes[child].path, nodes[child].label, countOf(store.tagCount, child),
                            depth);
                    walk(child, depth + 1);
                });
            }
            allNone(box, 'tags', paths);
            itemRow(box, 'tags', '', '(no tags)', countOf(store.tagCount, 0) - inChildren, 0);
            walk(0, 0);
        });

        panel('rules', 'Rules', fillRules);
        panel('settings', 'Settings', fillSettings);
        panels.scrollTop = scroll;
    }

    window.setInterval(function () {
        var active = document.activeElement;
        // A field being typed in, or a list being chosen from, is not drawn again under the user.
        var busy = active && panels.contains(active) && /^(INPUT|SELECT|TEXTAREA)$/.test(active.tagName);
        if (panelsDue && shownNow() && !busy) {
            renderPanels();
        }
    }, panelEveryMs);

    // ---- Rules ----

    var fieldNames = {line: 'line', message: 'message', service: 'service', source: 'source', tag: 'tag',
                      key: 'key', keyName: 'key (Name)', level: 'level'};
    var actionNames = {hide: 'Hide', show: 'Show', highlight: 'Highlight'};

    function ruleText(rule) {
        var field = rule.field === 'key' ? rule.key : rule.field === 'keyName' ? rule.key + ' (Name)' :
            fieldNames[rule.field];
        return field + ' ' + rule.op + ' ' + (rule.value === '' ? '""' : rule.value);
    }

    function nextColour() {
        var used = state.rules.filter(function (rule) {
            return rule.action === 'highlight';
        }).length;
        return highlightColours[used % highlightColours.length];
    }

    function addRule(rule) {
        if (rule.action === 'highlight' && !rule.colour) {
            rule.colour = nextColour();
        }
        if (V.addRule(state.rules, rule)) {
            stateChanged();
        }
    }

    var ruleForm = {field: 'message', key: '', op: 'contains', value: '', action: 'hide', problem: ''};

    function fillRules(box) {
        if (state.rules.length === 0) {
            box.appendChild(el('p', 'hint', 'No rules. Add one below, or right-click a line.'));
        }
        state.rules.forEach(function (rule, index) {
            var problem = '';
            compiled.problems.forEach(function (entry) {
                if (entry.rule === index) {
                    problem = entry.problem;
                }
            });
            var row = el('div', 'rule' + (problem ? ' problem' : ''));
            var box2 = el('input');
            box2.type = 'checkbox';
            box2.checked = rule.enabled !== false;
            box2.title = 'Use this rule';
            box2.addEventListener('change', function () {
                rule.enabled = box2.checked;
                stateChanged();
            });
            row.appendChild(box2);
            var what = el('span', 'what');
            if (rule.action === 'highlight') {
                var swatch = el('span', 'swatch');
                swatch.style.background = rule.colour || highlightColours[0];
                what.appendChild(swatch);
            }
            what.appendChild(document.createTextNode(ruleText(rule) + ' '));
            what.appendChild(el('span', 'action', '→ ' + actionNames[rule.action]));
            if (problem) {
                what.title = problem;
            }
            row.appendChild(what);
            row.appendChild(button('×', 'small', function () {
                state.rules.splice(index, 1);
                stateChanged();
            }));
            box.appendChild(row);
        });

        var form = el('div', 'rule-form');
        var field = el('select');
        V.fields.forEach(function (name) {
            var option = el('option', '', fieldNames[name]);
            option.value = name;
            field.appendChild(option);
        });
        field.value = ruleForm.field;
        var key = el('input');
        key.type = 'text';
        key.placeholder = 'key, such as corr';
        key.value = ruleForm.key;
        var op = el('select');
        V.operators.forEach(function (name) {
            var option = el('option', '', name);
            option.value = name;
            op.appendChild(option);
        });
        op.value = ruleForm.op;
        var value = el('input', 'wide');
        value.type = 'text';
        value.placeholder = 'value';
        value.value = ruleForm.value;
        var action = el('select');
        V.actions.forEach(function (name) {
            var option = el('option', '', actionNames[name]);
            option.value = name;
            action.appendChild(option);
        });
        action.value = ruleForm.action;
        function remember() {
            ruleForm.field = field.value;
            ruleForm.key = key.value;
            ruleForm.op = op.value;
            ruleForm.value = value.value;
            ruleForm.action = action.value;
            key.hidden = field.value !== 'key' && field.value !== 'keyName';
        }
        [field, key, op, value, action].forEach(function (control) {
            control.addEventListener('change', remember);
            control.addEventListener('input', remember);
        });
        remember();
        var add = button('Add rule', 'small', function () {
            remember();
            var rule = {field: ruleForm.field, key: ruleForm.key.trim(), op: ruleForm.op, value: ruleForm.value,
                        action: ruleForm.action};
            var check = V.compileCondition(rule);
            if (check.test === null) {
                ruleForm.problem = check.problem;
                renderPanels();
                return;
            }
            ruleForm.problem = '';
            ruleForm.value = '';
            addRule(rule);
        });
        value.addEventListener('keydown', function (event) {
            if (event.key === 'Enter') {
                add.click();
            }
        });
        form.appendChild(field);
        form.appendChild(key);
        form.appendChild(op);
        form.appendChild(action);
        form.appendChild(value);
        add.className = 'small wide';
        form.appendChild(add);
        box.appendChild(form);
        if (ruleForm.problem) {
            box.appendChild(el('p', 'problem-text', ruleForm.problem));
        }
        box.appendChild(el('p', 'hint', 'Hide always wins. With a Show rule, a line must match at least one. ' +
                                        'Highlight only colours.'));
    }

    // ---- Settings ----

    var settingsProblem = '';

    function fillSettings(box) {
        var form = el('div', 'settings-form');
        function numberField(label, value, min, max) {
            form.appendChild(el('label', '', label));
            var input = el('input');
            input.type = 'number';
            input.min = String(min);
            input.max = String(max);
            input.value = String(value);
            form.appendChild(input);
            return input;
        }
        var capacity = numberField('Lines kept', settings.capacity, 1000, maxCapacity);
        var startLines = numberField('Lines read at the start', settings.startLines, 0, maxRead);
        form.appendChild(el('label', 'wide', 'Line pattern (a regular expression; empty for [LEVEL] Source [Tag] ...)'));
        var header = el('input', 'wide');
        header.type = 'text';
        header.value = settings.header;
        header.placeholder = V.defaultHeader;
        form.appendChild(header);
        form.appendChild(el('label', '', 'Its groups'));
        var groups = el('input');
        groups.type = 'text';
        groups.value = settings.groups;
        groups.title = 'The regular expression\'s groups in order: level, source, tags, message';
        form.appendChild(groups);
        var apply = button('Apply and read again', 'small wide', function () {
            var next = {
                capacity: Math.max(1000, Math.min(maxCapacity, Math.floor(Number(capacity.value) || 0))),
                startLines: Math.max(0, Math.min(maxRead, Math.floor(Number(startLines.value) || 0))),
                header: header.value,
                groups: groups.value.trim() === '' ? 'level source tags message' : groups.value,
                read: settings.read
            };
            var made = V.makeParser(next.header.trim() === '' ? null :
                {header: next.header, groups: next.groups.trim().split(/[\s,]+/)});
            if (made.parser === null) {
                settingsProblem = made.problem;
                renderPanels();
                return;
            }
            settingsProblem = '';
            settings = next;
            save(settingsKey, settings);
            parser = made.parser;
            restartStore();
        });
        form.appendChild(apply);
        box.appendChild(form);
        if (settingsProblem) {
            box.appendChild(el('p', 'problem-text', settingsProblem));
        }
        box.appendChild(el('p', 'hint', 'Kept in this browser. Changing them empties the list and reads again.'));
    }

    // ---- The search and the exemption ----

    var searchTimer = null;

    searchBox.addEventListener('input', function () {
        window.clearTimeout(searchTimer);
        searchTimer = window.setTimeout(function () {
            state.search.text = searchBox.value;
            stateChanged();
        }, 250);
    });

    searchBox.addEventListener('keydown', function (event) {
        if (event.key !== 'Enter') {
            return;
        }
        event.preventDefault();
        window.clearTimeout(searchTimer);
        if (state.search.text !== searchBox.value) {
            state.search.text = searchBox.value;
            stateChanged();
        }
        if (state.search.mode === 'find') {
            findNext(event.shiftKey ? -1 : 1);
        }
    });

    function findNext(direction) {
        var count = shownLength();
        if (count === 0 || !compiled.finding) {
            return;
        }
        var start = selected >= 0 ? shownIndexOf(selected) : (direction > 0 ? -1 : count);
        if (start < 0 && selected >= 0) {
            start = shownIndexFrom(selected) - (direction > 0 ? 1 : 0);
        }
        for (var step = 1; step <= count; step += 1) {
            var index = ((start + direction * step) % count + count) % count;
            if (compiled.found(shownAt(index))) {
                reveal(shownAt(index));
                return;
            }
        }
        setText(statusText, 'Not found among the shown lines.');
    }

    function setMode(mode) {
        state.search.mode = mode;
        stateChanged();
    }

    modeFilter.addEventListener('click', function () {
        setMode('filter');
    });
    modeFind.addEventListener('click', function () {
        setMode('find');
    });

    exemptBox.addEventListener('change', function () {
        state.exempt.enabled = exemptBox.checked;
        stateChanged();
    });
    exemptLevel.addEventListener('change', function () {
        state.exempt.level = exemptLevel.value;
        stateChanged();
    });

    function showControls() {
        if (searchBox.value !== state.search.text && document.activeElement !== searchBox) {
            searchBox.value = state.search.text;
        }
        var searchProblem = '';
        compiled.problems.forEach(function (problem) {
            if (problem.rule < 0) {
                searchProblem = problem.problem;
            }
        });
        searchBox.className = 'search-box' + (searchProblem ? ' problem' : '');
        searchBox.title = searchProblem || 'Text without regard to case, or /a regular expression/. ' +
            'In Find mode, Enter goes to the next line found and Shift+Enter to the one before.';
        modeFilter.className = 'small mode-filter' + (state.search.mode === 'filter' ? ' on' : '');
        modeFind.className = 'small mode-find' + (state.search.mode === 'find' ? ' on' : '');
        exemptBox.checked = state.exempt.enabled;
        exemptLevel.value = state.exempt.level;
    }

    // ---- The right-click menu ----

    var menu = null;

    function closeMenu() {
        if (menu !== null) {
            menu.parentNode.removeChild(menu);
            menu = null;
        }
    }

    document.addEventListener('mousedown', function (event) {
        if (menu !== null && !menu.contains(event.target)) {
            closeMenu();
        }
        if (pop !== null && !pop.contains(event.target) && event.target !== readButton &&
            event.target !== saveAsButton) {
            closePop();
        }
    });
    document.addEventListener('keydown', function (event) {
        if (event.key === 'Escape') {
            closeMenu();
            closePop();
        }
    });

    function placeFloating(node, x, y) {
        document.body.appendChild(node);
        var width = node.offsetWidth;
        var height = node.offsetHeight;
        node.style.left = Math.max(4, Math.min(x, window.innerWidth - width - 4)) + 'px';
        node.style.top = Math.max(4, Math.min(y, window.innerHeight - height - 4)) + 'px';
    }

    function menuEntry(container, text, enabled, action) {
        var entry = el('button', 'entry', text);
        entry.type = 'button';
        entry.disabled = !enabled;
        entry.addEventListener('click', function () {
            closeMenu();
            action();
        });
        container.appendChild(entry);
    }

    function menuChoices(container, label, choices) {
        var row = el('div', 'inline');
        row.appendChild(el('span', 'label', label));
        choices.forEach(function (choice) {
            row.appendChild(button(choice[0], 'small', function () {
                closeMenu();
                choice[1]();
            }));
        });
        container.appendChild(row);
    }

    function showMenu(seq, x, y) {
        closeMenu();
        closePop();
        menu = el('div', 'viewer-menu');
        var source = store.source(seq);
        var service = store.service(seq);
        if (source !== '') {
            menuEntry(menu, 'Hide source ' + source, true, function () {
                toggleHidden('sources', source, true);
            });
            menuEntry(menu, 'Show only source ' + source, true, function () {
                addRule({field: 'source', op: '=', value: source, action: 'show'});
            });
        }
        menuEntry(menu, 'Hide service ' + serviceLabel(service), true, function () {
            toggleHidden('services', service, true);
        });
        var nodes = store.tagNodes(seq);
        if (nodes.length > 0) {
            menu.appendChild(el('div', 'heading', 'Hide tag'));
            nodes.forEach(function (node) {
                var path = store.tags.nodes[node].path;
                menuEntry(menu, '    ' + path, true, function () {
                    toggleHidden('tags', path, true);
                });
            });
        }
        var pairs = store.pairList(seq);
        if (pairs.length > 0) {
            menu.appendChild(el('hr'));
            menu.appendChild(el('div', 'heading', 'Rule by key'));
            pairs.forEach(function (pair) {
                var byValue = {field: 'key', key: pair.key, op: '=', value: pair.value};
                menuChoices(menu, pair.key + ' = ' + pair.value, ruleChoices(byValue));
                if (pair.name !== '') {
                    var byName = {field: 'keyName', key: pair.key, op: '=', value: pair.name};
                    menuChoices(menu, pair.key + ' = ' + pair.name, ruleChoices(byName));
                }
            });
        }
        menu.appendChild(el('hr'));
        var corr = store.pair(seq, 'corr');
        var canFollow = corr !== null && corr.value !== '' && corr.value !== '0';
        menuEntry(menu, canFollow ? 'Follow this corr (' + corr.value + ')' : 'Follow this corr', canFollow,
                  function () {
                      addRule({field: 'key', key: 'corr', op: '=', value: corr.value, action: 'show'});
                  });
        menuEntry(menu, 'Open in the event view', true, function () {
            openEvents(seq);
        });
        menuEntry(menu, 'Copy the line', true, function () {
            copyText(store.line(seq));
        });
        menuEntry(menu, 'Copy the message', true, function () {
            copyText(store.message(seq));
        });
        placeFloating(menu, x, y);
    }

    function ruleChoices(condition) {
        return ['hide', 'show', 'highlight'].map(function (action) {
            return [actionNames[action], function () {
                addRule({field: condition.field, key: condition.key, op: condition.op, value: condition.value,
                         action: action});
            }];
        });
    }

    list.addEventListener('contextmenu', function (event) {
        var row = rowOf(event.target);
        if (row === null || row.seq < 0) {
            return;
        }
        event.preventDefault();
        select(row.seq);
        showMenu(row.seq, event.clientX, event.clientY);
    });

    // ---- Small forms over the view ----

    var pop = null;

    function closePop() {
        if (pop !== null) {
            pop.parentNode.removeChild(pop);
            pop = null;
        }
    }

    function openPop(anchor, fill) {
        closeMenu();
        closePop();
        pop = el('div', 'viewer-pop');
        fill(pop);
        var box = anchor.getBoundingClientRect();
        placeFloating(pop, box.left, box.bottom + 4);
    }

    // ---- Reading ----

    // mode: live, paused or file. names: what is read, worked out from the settings and the newest report.
    var reading = {mode: 'live', cursor: '', busy: false, generation: 0, names: [], problem: '', fileName: '',
                   lastAnswer: 0, begun: false};
    var reportNames = [];
    // Every service a report has named since the page opened. Reading every service reads all of these, so the set
    // only grows: journalctl reads on from a cursor correctly only while the cursor's own line is among those read.
    var seenNames = [];
    var reportSeen = false;
    // Without a report this long after the start, the viewer reads what it can name: the manager.
    var reportWaitMs = 3000;

    function readNames() {
        var names = settings.read.all ? [managerName].concat(seenNames) : settings.read.names.slice();
        var seen = {};
        return names.filter(function (name) {
            if (seen[name]) {
                return false;
            }
            seen[name] = true;
            return true;
        });
    }

    // Lines asked for in one read. The journal server gives journalctl 5 s; where 10,000 lines take longer, as on a
    // slow machine or a large journal, the read is refused, so the step halves after each such refusal and grows
    // back by a quarter after every readsBeforeGrowing reads in a row that took less than a second. A size that was
    // refused caps the growth at 80 % of it for ceilingMs, so the reader does not keep losing 5 s finding it again.
    var minRead = 250;
    var readsBeforeGrowing = 10;
    var quickReadMs = 1000;
    var ceilingMs = 300000;
    reading.step = maxRead;
    reading.quickReads = 0;
    reading.ceiling = maxRead;
    reading.ceilingUntil = 0;

    function growthLimit() {
        return Date.now() < reading.ceilingUntil ? Math.max(minRead, Math.floor(reading.ceiling * 0.8)) : maxRead;
    }

    function readLines() {
        return reading.cursor === '' ? Math.max(1, Math.min(settings.startLines, reading.step)) : reading.step;
    }

    function readUrl() {
        return 'api/journal?kind=services&value=' + encodeURIComponent(reading.names.join(',')) +
            '&lines=' + readLines() +
            (reading.cursor === '' ? '' : '&cursor=' + encodeURIComponent(reading.cursor));
    }

    // A refusal because the read took too long, or no answer from the journal server in time.
    function tooSlow(answer) {
        var data = answer.data;
        return answer.status === 504 ||
            (answer.status === 502 && data && typeof data.detail === 'string' && data.detail.indexOf('longer') >= 0);
    }

    function poll() {
        if (!started || reading.mode !== 'live' || reading.busy || reading.names.length === 0) {
            return;
        }
        reading.busy = true;
        var generation = reading.generation;
        var first = reading.cursor === '';
        var askedAt = Date.now();
        fetch(readUrl(), {credentials: 'same-origin'}).then(function (response) {
            return response.text().then(function (text) {
                var data = null;
                try {
                    data = JSON.parse(text);
                } catch (e) {
                    data = null;
                }
                return {ok: response.ok, status: response.status, data: data, text: text};
            });
        }).catch(function () {
            return {ok: false, status: 0, data: null, text: ''};
        }).then(function (answer) {
            if (generation !== reading.generation) {
                return;
            }
            reading.busy = false;
            var data = answer.data;
            if (!answer.ok || data === null || typeof data !== 'object' || !Array.isArray(data.entries)) {
                reading.quickReads = 0;
                if (tooSlow(answer) && reading.step > minRead) {
                    reading.ceiling = reading.step;
                    reading.ceilingUntil = Date.now() + ceilingMs;
                    reading.step = Math.max(minRead, Math.floor(reading.step / 2));
                    reading.problem = '';
                    showStatus();
                    window.setTimeout(poll, 0);
                    return;
                }
                reading.problem = answer.status === 0 ? 'No answer from this page\'s server.' :
                    data && data.error ? data.error : 'This page\'s server answered ' + answer.status + '.';
                showStatus();
                render(false);
                return;
            }
            reading.problem = '';
            reading.lastAnswer = Date.now();
            if (Date.now() - askedAt < quickReadMs) {
                reading.quickReads += 1;
                if (reading.quickReads >= readsBeforeGrowing && reading.step < growthLimit()) {
                    reading.step = Math.min(growthLimit(), Math.ceil(reading.step * 1.25));
                    reading.quickReads = 0;
                }
            } else {
                reading.quickReads = 0;
            }
            if (first && settings.startLines === 0) {
                // Only the cursor is wanted: the line read to get it is older than the start.
                data.entries = [];
            }
            addLines(data.entries);
            if (typeof data.cursor === 'string' && data.cursor !== '') {
                reading.cursor = data.cursor;
            }
            if (data.full === true && !first) {
                window.setTimeout(poll, 0);
            }
        });
    }

    function restartStore() {
        store = new V.Store(settings.capacity);
        shown = newShown();
        selected = -1;
        following = true;
        compiled = V.compileView(store, state);
        showDetail();
        if (window.GozViewer.ui && window.GozViewer.ui.storeChanged) {
            window.GozViewer.ui.storeChanged();
        }
        rebuildShown();
        renderPanels();
        if (reading.mode !== 'file') {
            restartReading();
        }
    }

    function restartReading() {
        reading.begun = true;
        reading.generation += 1;
        reading.busy = false;
        reading.cursor = '';
        reading.names = readNames();
        reading.problem = '';
        showStatus();
        poll();
    }

    function setReadNames(all, names) {
        settings.read = {all: all, names: names};
        save(settingsKey, settings);
        var next = readNames();
        if (next.join(',') !== reading.names.join(',')) {
            restartStore();
        }
    }

    readButton.addEventListener('click', function () {
        if (pop !== null) {
            closePop();
            return;
        }
        openPop(readButton, function (box) {
            box.appendChild(el('div', '', 'Read the journals of'));
            var listBox = el('div', 'read-list');
            var all = el('label', 'check');
            var allBox = el('input');
            allBox.type = 'checkbox';
            allBox.checked = settings.read.all;
            all.appendChild(allBox);
            all.appendChild(document.createTextNode(' Every service and the manager'));
            listBox.appendChild(all);
            var boxes = [];
            var choices = [managerName].concat(seenNames);
            settings.read.names.forEach(function (name) {
                if (choices.indexOf(name) < 0) {
                    choices.push(name);
                }
            });
            choices.forEach(function (name) {
                var row = el('label', 'check');
                var check = el('input');
                check.type = 'checkbox';
                check.value = name;
                check.checked = settings.read.all || settings.read.names.indexOf(name) >= 0;
                check.disabled = settings.read.all;
                row.appendChild(check);
                row.appendChild(document.createTextNode(' ' + (name === managerName ?
                    'The manager (' + managerLabel + ')' : name)));
                row.style.paddingLeft = '18px';
                listBox.appendChild(row);
                boxes.push(check);
            });
            allBox.addEventListener('change', function () {
                boxes.forEach(function (check) {
                    check.disabled = allBox.checked;
                    if (allBox.checked) {
                        check.checked = true;
                    }
                });
            });
            box.appendChild(listBox);
            var row = el('div', 'pop-row');
            row.appendChild(button('Read', 'small', function () {
                var names = boxes.filter(function (check) {
                    return check.checked;
                }).map(function (check) {
                    return check.value;
                });
                closePop();
                setReadNames(allBox.checked, names);
            }));
            row.appendChild(button('Cancel', 'small', closePop));
            box.appendChild(row);
            box.appendChild(el('p', 'hint', 'A change empties the list and reads again. To only hide a service, ' +
                                            'untick it in the Services panel.'));
        });
    });

    pauseButton.addEventListener('click', function () {
        if (reading.mode === 'live') {
            reading.mode = 'paused';
        } else if (reading.mode === 'paused') {
            reading.mode = 'live';
            poll();
        }
        showStatus();
    });

    openButton.addEventListener('click', function () {
        pickFile('.log,.txt,text/plain', function (name, text, modified) {
            reading.generation += 1;
            reading.mode = 'file';
            reading.fileName = name;
            reading.problem = '';
            store = new V.Store(settings.capacity);
            shown = newShown();
            selected = -1;
            following = false;
            compiled = V.compileView(store, state);
            if (window.GozViewer.ui && window.GozViewer.ui.storeChanged) {
                window.GozViewer.ui.storeChanged();
            }
            var day = new Date(modified || Date.now());
            day.setHours(0, 0, 0, 0);
            var lines = text.split(/\r?\n/);
            if (lines.length > 0 && lines[lines.length - 1] === '') {
                lines.pop();
            }
            var previous = 0;
            var entries = lines.map(function (line) {
                var read = V.fileLine(line, day.getTime(), previous);
                previous = read.timeUs;
                return {timeUs: read.timeUs, service: read.service, pid: read.pid, message: read.text,
                        priority: null};
            });
            addLines(entries);
            rebuildShown();
            renderPanels();
            showDetail();
            list.scrollTop = 0;
        });
    });

    liveButton.addEventListener('click', function () {
        reading.mode = 'live';
        reading.fileName = '';
        restartStore();
    });

    var progressBar = null;

    function showStatus() {
        var mode = reading.mode;
        liveDot.className = 'live-dot ' + (reading.problem ? 'failed' : mode);
        setText(sourceText, mode === 'file' ? reading.fileName : mode === 'paused' ? 'Paused' :
            reading.problem ? 'Not reading' : 'Live');
        pauseButton.hidden = mode === 'file';
        setText(pauseButton, mode === 'paused' ? 'Resume' : 'Pause');
        readButton.hidden = mode === 'file';
        liveButton.hidden = mode !== 'file';
        var text;
        if (reading.problem && mode === 'live') {
            text = reading.problem;
        } else {
            text = plural(shownLength(), 'line', 'lines') + ' shown of ' + store.count.toLocaleString();
            if (store.count === store.capacity) {
                text += ' (full: the oldest leave)';
            }
            if (mode === 'live' && reading.step < maxRead) {
                text += '; reading ' + reading.step.toLocaleString() + ' lines at a time, as the journal is slow here';
            }
        }
        statusText.className = 'status' + (reading.problem && mode === 'live' ? ' failed' : '');
        setText(statusText, text);
        if (rebuild.running) {
            if (progressBar === null) {
                progressBar = el('span', 'progress');
                progressBar.appendChild(el('span'));
            }
            var total = Math.max(1, store.next - store.oldest());
            progressBar.firstChild.style.width = Math.round(100 * (rebuild.next - store.oldest()) / total) + '%';
            statusText.appendChild(document.createTextNode(' Filtering'));
            statusText.appendChild(progressBar);
        }
    }

    // ---- Profiles ----

    function storedProfiles() {
        var profiles = load(profilesKey, {});
        return profiles && typeof profiles === 'object' ? profiles : {};
    }

    function markDirty() {
        var dirty = V.profileText(state) !== savedText;
        dirtyMark.hidden = !dirty;
        saveButton.disabled = profileName === noProfile || !dirty;
    }

    function showProfiles() {
        clear(profileSelect);
        var none = el('option', '', '(none)');
        none.value = noProfile;
        profileSelect.appendChild(none);
        Object.keys(storedProfiles()).sort().forEach(function (name) {
            var option = el('option', '', name);
            option.value = name;
            profileSelect.appendChild(option);
        });
        profileSelect.value = profileName;
        deleteButton.disabled = profileName === noProfile;
        markDirty();
    }

    function useState(next, name) {
        state = next;
        profileName = name;
        savedText = V.profileText(state);
        save(lastProfileKey, name);
        showProfiles();
        stateChanged();
    }

    function loadProfile(name) {
        if (name === noProfile) {
            useState(V.defaultState(), noProfile);
            return;
        }
        var data = storedProfiles()[name];
        var read = V.stateFromProfile(data);
        useState(read.state, name);
        if (read.problems.length > 0) {
            setText(statusText, 'Profile ' + name + ': ' + read.problems.join(' '));
        }
    }

    profileSelect.addEventListener('change', function () {
        if (!dirtyMark.hidden && !window.confirm('The profile has changes that are not saved. Leave them?')) {
            profileSelect.value = profileName;
            return;
        }
        loadProfile(profileSelect.value);
    });

    function saveAs(name) {
        var profiles = storedProfiles();
        profiles[name] = JSON.parse(V.profileText(state));
        if (!save(profilesKey, profiles)) {
            setText(statusText, 'This browser does not keep profiles; use Export to save it to a file.');
            return;
        }
        profileName = name;
        savedText = V.profileText(state);
        save(lastProfileKey, name);
        showProfiles();
    }

    saveButton.addEventListener('click', function () {
        if (profileName !== noProfile) {
            saveAs(profileName);
        }
    });

    saveAsButton.addEventListener('click', function () {
        openPop(saveAsButton, function (box) {
            box.appendChild(el('div', '', 'Save the profile as'));
            var row = el('div', 'pop-row');
            var name = el('input');
            name.type = 'text';
            name.value = profileName;
            name.placeholder = 'Name';
            var problem = el('p', 'problem-text');
            problem.hidden = true;
            function done() {
                var text = name.value.trim();
                if (text === '') {
                    problem.textContent = 'Give it a name.';
                    problem.hidden = false;
                    return;
                }
                if (text !== profileName && storedProfiles()[text] &&
                    !window.confirm('A profile called ' + text + ' exists. Replace it?')) {
                    return;
                }
                closePop();
                saveAs(text);
            }
            name.addEventListener('keydown', function (event) {
                if (event.key === 'Enter') {
                    done();
                }
            });
            row.appendChild(name);
            row.appendChild(button('Save', 'small', done));
            row.appendChild(button('Cancel', 'small', closePop));
            box.appendChild(row);
            box.appendChild(problem);
            window.setTimeout(function () {
                name.focus();
                name.select();
            }, 0);
        });
    });

    deleteButton.addEventListener('click', function () {
        if (profileName === noProfile || !window.confirm('Delete the profile ' + profileName + '?')) {
            return;
        }
        var profiles = storedProfiles();
        delete profiles[profileName];
        save(profilesKey, profiles);
        profileName = noProfile;
        savedText = V.profileText(V.defaultState());
        save(lastProfileKey, noProfile);
        showProfiles();
    });

    exportButton.addEventListener('click', function () {
        var name = profileName === noProfile ? 'viewer-profile' : profileName;
        download(name.replace(/[^A-Za-z0-9._-]+/g, '_') + '.json', V.profileText(state));
    });

    importButton.addEventListener('click', function () {
        pickFile('.json,application/json', function (fileName, text) {
            var data;
            try {
                data = JSON.parse(text);
            } catch (e) {
                setText(statusText, fileName + ' is not JSON: ' + e.message);
                return;
            }
            var read = V.stateFromProfile(data);
            var name = fileName.replace(/\.json$/i, '');
            state = read.state;
            saveAs(name);
            stateChanged();
            if (read.problems.length > 0) {
                setText(statusText, 'Loaded ' + name + ', without: ' + read.problems.join(' '));
            }
        });
    });

    // ---- The event view, in viewer-events.js ----

    function openEvents(seq) {
        if (window.GozViewer.ui && window.GozViewer.ui.openEvents) {
            window.GozViewer.ui.openEvents(seq);
        }
    }

    eventsButton.addEventListener('click', function () {
        openEvents(selected);
    });

    // What viewer-events.js uses.
    window.GozViewer.ui = {
        element: element,
        main: main,
        store: function () {
            return store;
        },
        state: function () {
            return state;
        },
        compiled: function () {
            return compiled;
        },
        serviceLabel: serviceLabel,
        colourIndex: colourIndex,
        rowHeight: rowHeight,
        // Shows the line in the main list, selected; false when the filters hide it.
        reveal: reveal,
        // The event view's query is part of the profile.
        eventsChanged: function () {
            markDirty();
        },
        // The event view takes the main list's place while it is open.
        hideList: function () {
            listHead.hidden = true;
            listWrap.hidden = true;
            detail.hidden = true;
        },
        showList: function () {
            listHead.hidden = false;
            listWrap.hidden = false;
            showDetail();
            render(true);
        },
        say: function (text) {
            setText(statusText, text);
        },
        button: button,
        el: el,
        setText: setText,
        clear: clear,
        plural: plural,
        fillHead: fillHead,
        showMenu: showMenu
    };

    // ---- The view ----

    function shownNow() {
        return element.parentNode !== null && !element.hidden;
    }

    window.Goz.on('report', function (report) {
        reportNames = report.services.map(function (service) {
            return service.name;
        });
        reportNames.forEach(function (name) {
            if (seenNames.indexOf(name) < 0) {
                seenNames.push(name);
            }
        });
        reportSeen = true;
        var next = readNames();
        if (started && !reading.begun && reading.mode !== 'file') {
            restartReading();
        } else if (started && reading.mode !== 'file' && next.join(',') !== reading.names.join(',')) {
            // A new service joins the merged read from now on. Names only join, never leave, so the cursor's own
            // line is still among those read and the cursor still holds.
            var cursor = reading.cursor;
            reading.generation += 1;
            reading.busy = false;
            reading.names = next;
            reading.cursor = cursor;
            poll();
        }
    });

    function start() {
        if (started) {
            return;
        }
        started = true;
        var last = load(lastProfileKey, noProfile);
        if (typeof last === 'string' && last !== noProfile && storedProfiles()[last]) {
            loadProfile(last);
        } else {
            showProfiles();
            stateChanged();
        }
        // Every service's history is read in one go, so the first read waits for the report that names them.
        if (reportSeen || !settings.read.all) {
            restartReading();
        } else {
            window.setTimeout(function () {
                if (!reading.begun) {
                    restartReading();
                }
            }, reportWaitMs);
        }
        window.setInterval(poll, pollMs);
    }

    window.Goz.addView({
        id: 'viewer',
        title: 'Viewer',
        element: element,
        show: function () {
            start();
            following = following || shownLength() === 0;
            render(true);
            renderPanels();
            window.setTimeout(function () {
                list.focus();
            }, 0);
        }
    });

    showControls();
    showStatus();
}());
