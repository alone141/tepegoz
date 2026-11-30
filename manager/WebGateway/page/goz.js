// Written for Firefox 75, the browser Ubuntu 20.04 was released with: nothing newer than that is used.
// The server sends each value as tepegoz status would show it; this file only puts the values in the table.
(function () {
    'use strict';

    // Without a report for this long the page says so, as tepegoz status does.
    var staleAfterMs = 5000;
    var noValue = '-';
    var stateOrder = ['Running', 'Starting', 'Unhealthy', 'Stopped', 'Unknown'];

    var table = document.getElementById('services');
    var body = table.tBodies[0];
    var summary = document.getElementById('summary');
    var notice = document.getElementById('notice');
    var restartNote = document.getElementById('restart-note');
    // The row of each service, by name, so a report changes the cells in place.
    var rows = {};

    function setText(element, text) {
        if (element.textContent !== text) {
            element.textContent = text;
        }
    }

    function setClass(element, name) {
        if (element.className !== name) {
            element.className = name;
        }
    }

    function shown(value) {
        return value === null || value === undefined ? noValue : String(value);
    }

    function cellClass(base, value) {
        return value === null || value === undefined ? base + ' empty' : base;
    }

    function newRow() {
        var row = document.createElement('tr');
        var cells = {};
        ['name', 'state', 'pid', 'uptime', 'cpu', 'memory', 'gpu', 'vram', 'heartbeat', 'restarts']
            .forEach(function (key) {
                cells[key] = row.appendChild(document.createElement('td'));
            });
        return { row: row, cells: cells };
    }

    function fillRow(entry, service) {
        var cells = entry.cells;
        var cpu = service.cpuPercent === null ? null : service.cpuPercent.toFixed(1);
        setText(cells.name, service.restartToApply ? service.name + ' *' : service.name);
        setClass(cells.name, 'name');
        setText(cells.state, service.state);
        setClass(cells.state, 'state state-' + service.state.toLowerCase());
        setText(cells.pid, shown(service.pid));
        setClass(cells.pid, cellClass('number', service.pid));
        setText(cells.uptime, shown(service.uptime));
        setClass(cells.uptime, cellClass('number', service.uptime));
        setText(cells.cpu, shown(cpu));
        setClass(cells.cpu, cellClass('number', cpu));
        setText(cells.memory, shown(service.memory));
        setClass(cells.memory, cellClass('number', service.memory));
        setText(cells.gpu, shown(service.gpuPercent));
        setClass(cells.gpu, cellClass('number gpu', service.gpuPercent));
        setText(cells.vram, shown(service.vram));
        setClass(cells.vram, cellClass('number gpu', service.vram));
        setText(cells.heartbeat, shown(service.heartbeat));
        setClass(cells.heartbeat, service.missedBeats > 0 ? 'missed' : cellClass('', service.heartbeat));
        setText(cells.restarts, String(service.restarts));
        setClass(cells.restarts, 'number');
    }

    function countsText(services) {
        if (services.length === 0) {
            return 'no services';
        }

        var parts = [];
        stateOrder.forEach(function (state) {
            var count = services.filter(function (service) { return service.state === state; }).length;
            if (count > 0) {
                parts.push(count + ' ' + state.toLowerCase());
            }
        });
        return services.length + (services.length === 1 ? ' service: ' : ' services: ') + parts.join(', ');
    }

    function showReport(report) {
        var seen = {};
        var marked = false;
        var gpu = false;

        report.services.forEach(function (service, index) {
            var entry = rows[service.name];
            if (!entry) {
                entry = rows[service.name] = newRow();
            }
            fillRow(entry, service);
            // Rows stay in the report's order, which is the order the manager starts the services in.
            if (body.children[index] !== entry.row) {
                body.insertBefore(entry.row, body.children[index] || null);
            }
            seen[service.name] = true;
            marked = marked || service.restartToApply;
            gpu = gpu || service.vram !== null;
        });

        Object.keys(rows).forEach(function (name) {
            if (!seen[name]) {
                body.removeChild(rows[name].row);
                delete rows[name];
            }
        });

        setText(summary, report.machine + ' | ' + countsText(report.services));
        setClass(table, gpu ? 'has-gpu' : '');
        restartNote.hidden = !marked;
    }

    function showNotice(text) {
        setText(notice, text);
        notice.hidden = text === '';
        document.body.className = text === '' ? '' : 'stale';
    }

    var source = new EventSource('api/events');

    source.addEventListener('report', function (event) {
        showReport(JSON.parse(event.data));
        showNotice('');
    });

    source.addEventListener('quiet', function (event) {
        var since = JSON.parse(event.data).sinceMs;
        if (since === null) {
            showNotice('No report from the manager yet');
        } else if (since >= staleAfterMs) {
            showNotice('No report for ' + Math.floor(since / 1000) + 's');
        }
    });

    // The browser opens the stream again by itself; until then the page says why nothing changes.
    source.onerror = function () {
        showNotice('No answer from this page\'s server');
    };
}());
