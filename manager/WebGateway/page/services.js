// The Services view: every service in a table, as tepegoz status shows it, with Start, Stop and Restart.
// Written for Firefox 75. The server sends each cell's text; this file only puts the texts in the table.
(function () {
    'use strict';

    var noValue = '-';
    var stateOrder = ['Running', 'Starting', 'Unhealthy', 'Stopped', 'Unknown'];
    var columns = [
        {key: 'name', title: 'Name'},
        {key: 'state', title: 'State'},
        {key: 'pid', title: 'PID', number: true},
        {key: 'uptime', title: 'Uptime', number: true},
        {key: 'cpu', title: 'CPU %', number: true},
        {key: 'memory', title: 'Memory', number: true},
        {key: 'gpu', title: 'GPU %', number: true, gpu: true},
        {key: 'vram', title: 'VRAM', number: true, gpu: true},
        {key: 'heartbeat', title: 'Heartbeat'},
        {key: 'restarts', title: 'Restarts', number: true},
        {key: 'actions', title: ''}
    ];

    var element = document.createElement('section');
    element.className = 'view services';
    element.innerHTML =
        '<div class="services-bar"><input type="search" class="services-filter" placeholder="Filter services" ' +
        'aria-label="Show only the services whose name has this text" spellcheck="false" autocomplete="off">' +
        '<span class="note services-shown" role="status" hidden></span></div>' +
        '<div class="scroll"><table><thead><tr></tr></thead><tbody></tbody></table></div>' +
        '<p class="note restart-note" hidden>* restart to apply: a reloaded definition takes effect at the ' +
        'service\'s next start</p>' +
        '<p class="message" role="status" hidden></p>';
    var table = element.querySelector('table');
    var body = table.tBodies[0];
    var restartNote = element.querySelector('.restart-note');
    var message = element.querySelector('.message');
    var filterBox = element.querySelector('.services-filter');
    var shownNote = element.querySelector('.services-shown');
    var headRow = table.tHead.rows[0];
    columns.forEach(function (column) {
        var cell = document.createElement('th');
        cell.scope = 'col';
        cell.textContent = column.title;
        cell.className = (column.number ? 'number' : '') + (column.gpu ? ' gpu' : '');
        headRow.appendChild(cell);
    });

    // The row of each service, by name, so a report changes the cells in place.
    var rows = {};
    // Services whose command waits for the manager's answer.
    var pending = {};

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
        var name = value === null || value === undefined ? base + ' empty' : base;
        return name.trim();
    }

    function showMessage(text, failed) {
        setText(message, text);
        message.className = failed ? 'message failed' : 'message';
        message.hidden = text === '';
    }

    var confirmed = {
        stop: function (name) {
            return window.confirm('Stop ' + name + '? It stays stopped until it is started.');
        },
        restart: function (name) {
            return window.confirm('Restart ' + name + '?');
        },
        start: function () {
            return true;
        }
    };

    function sendCommand(name, command) {
        if (!confirmed[command](name)) {
            return;
        }
        pending[name] = true;
        showRow(name);
        showMessage(command + ' ' + name + ': waiting for the manager', false);
        window.Goz.send('POST', 'api/services/' + encodeURIComponent(name) + '/' + command)
            .then(function (answer) {
                delete pending[name];
                showRow(name);
                var text = answer.data && answer.data.text ? answer.data.text :
                    answer.data && answer.data.error ? answer.data.error : answer.text.trim();
                var accepted = answer.data && answer.data.outcome === 'accepted';
                showMessage(command + ' ' + name + ': ' + text, !accepted);
            });
    }

    function newRow(name) {
        var row = document.createElement('tr');
        var cells = {};
        columns.forEach(function (column) {
            cells[column.key] = row.appendChild(document.createElement('td'));
        });
        // The name leads to the service's own view.
        var link = cells.name.appendChild(document.createElement('a'));
        link.href = '#service/' + encodeURIComponent(name);
        var buttons = {};
        ['start', 'stop', 'restart'].forEach(function (command) {
            var button = document.createElement('button');
            button.type = 'button';
            button.className = 'small';
            button.textContent = command.charAt(0).toUpperCase() + command.slice(1);
            button.addEventListener('click', function () {
                sendCommand(name, command);
            });
            buttons[command] = button;
            cells.actions.appendChild(button);
        });
        cells.actions.className = 'actions';
        return {row: row, cells: cells, buttons: buttons, link: link, service: null};
    }

    function showRow(name) {
        var entry = rows[name];
        if (!entry || !entry.service) {
            return;
        }
        var busy = pending[name] === true;
        entry.buttons.start.disabled = busy || entry.service.alive;
        entry.buttons.stop.disabled = busy || !entry.service.alive;
        entry.buttons.restart.disabled = busy || !entry.service.alive;
    }

    function fillRow(entry, service) {
        var cells = entry.cells;
        var text = service.text;
        entry.service = service;
        setText(entry.link, service.restartToApply ? service.name + ' *' : service.name);
        setClass(cells.name, 'name');
        setText(cells.state, service.state);
        setClass(cells.state, 'state state-' + service.state.toLowerCase());
        ['pid', 'uptime', 'cpu', 'memory', 'gpu', 'vram'].forEach(function (key) {
            setText(cells[key], shown(text[key]));
            setClass(cells[key], cellClass('number' + (key === 'gpu' || key === 'vram' ? ' gpu' : ''), text[key]));
        });
        setText(cells.heartbeat, shown(text.heartbeat));
        setClass(cells.heartbeat, service.missedBeats > 0 ? 'missed' : cellClass('', text.heartbeat));
        setText(cells.restarts, String(service.restarts));
        setClass(cells.restarts, 'number');
        showRow(service.name);
    }

    // As Göz's "Filter processes": the rows whose name has the text, in any case; an empty filter shows them all.
    function applyFilter() {
        var filter = filterBox.value.trim().toLowerCase();
        var names = Object.keys(rows);
        var shownCount = 0;
        names.forEach(function (name) {
            var visible = filter === '' || name.toLowerCase().indexOf(filter) >= 0;
            rows[name].row.hidden = !visible;
            shownCount += visible ? 1 : 0;
        });
        if (filter === '') {
            shownNote.hidden = true;
            return;
        }
        setText(shownNote, shownCount === 0 ? 'No service has "' + filterBox.value.trim() + '" in its name' :
            shownCount + ' of ' + names.length + ' shown');
        shownNote.hidden = false;
    }

    filterBox.addEventListener('input', applyFilter);

    function countsText(services) {
        if (services.length === 0) {
            return 'no services';
        }
        var parts = [];
        stateOrder.forEach(function (state) {
            var count = services.filter(function (service) {
                return service.state === state;
            }).length;
            if (count > 0) {
                parts.push(count + ' ' + state.toLowerCase());
            }
        });
        return services.length + (services.length === 1 ? ' service: ' : ' services: ') + parts.join(', ');
    }

    window.Goz.on('report', function (report) {
        var seen = {};
        var marked = false;
        var gpu = false;

        report.services.forEach(function (service, index) {
            var entry = rows[service.name];
            if (!entry) {
                entry = rows[service.name] = newRow(service.name);
            }
            fillRow(entry, service);
            // Rows stay in the report's order, which is the order the manager starts the services in.
            if (body.children[index] !== entry.row) {
                body.insertBefore(entry.row, body.children[index] || null);
            }
            seen[service.name] = true;
            marked = marked || service.restartToApply;
            gpu = gpu || service.vramBytes !== null;
        });

        Object.keys(rows).forEach(function (name) {
            if (!seen[name]) {
                body.removeChild(rows[name].row);
                delete rows[name];
            }
        });

        window.Goz.setSummary(report.machine + ' | ' + countsText(report.services));
        setClass(table, gpu ? 'has-gpu' : '');
        restartNote.hidden = !marked;
        applyFilter();
    });

    window.Goz.addView({id: 'services', title: 'Services', element: element});
}());
