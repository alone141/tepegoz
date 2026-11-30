// The Logs view: the manager's journal under the status of its unit, or a service's journal with the processes in
// its cgroup, each of which can show its own journal. All of it is read through the manager's journal server, as
// Göz reads it. Written for Firefox 75.
// A journal is asked for every 2 s with the cursor of the last entry shown, so only the entries after it come. The
// last 500 lines are kept, and a journal follows the newest line only while it is scrolled to the end.
(function () {
    'use strict';

    var pollMs = 2000;
    // As Göz: the newest 50 entries first, then those after the cursor, up to 1000: more than come in 2 s.
    var firstLines = 50;
    var followLines = 1000;
    var keptLines = 500;
    // The lines of each process take the next of Göz's colours, pid-0 to pid-9 in logs.css.
    var pidColours = 10;
    // How near the end, in pixels, still counts as at the end.
    var endSlack = 4;
    var noValue = '-';
    // The choice that stands for the manager; a service's name is never empty.
    var managerTarget = '';
    var aliveStates = ['Starting', 'Running', 'Unhealthy'];
    // Outcomes that say the journal server cannot be asked at all, rather than what it said about one request.
    var unreachable = ['noAnswer', 'badReply', 'badEndpoint'];

    var element = document.createElement('section');
    element.className = 'view logs';
    element.innerHTML =
        '<div class="log-target"><label for="log-target">Journal of</label>' +
        '<select id="log-target"><option value="">The manager</option></select></div>' +
        '<p class="message failed log-problem" role="status" hidden></p>' +
        '<div class="manager-part">' +
        '<h2>Unit status</h2>' +
        '<p class="note">systemctl status of the manager\'s unit, on the manager\'s machine</p>' +
        '<pre class="unit-status" tabindex="0">Reading the status...</pre>' +
        '<h2>Journal</h2>' +
        '<p class="note">The manager\'s own journal. New entries are added at the end; the view follows them ' +
        'while it is scrolled to the end.</p>' +
        '<div class="log manager-log" tabindex="0"></div>' +
        '<p class="message failed" hidden></p>' +
        '</div>' +
        '<div class="service-part" hidden>' +
        '<h2>cgroup PIDs</h2>' +
        '<p class="note members-note"></p>' +
        '<div class="scroll"><table><thead><tr>' +
        '<th scope="col">comm</th><th scope="col" class="number">PID</th><th scope="col" class="number">RSS</th>' +
        '<th scope="col">cmdline</th><th scope="col"></th>' +
        '</tr></thead><tbody></tbody></table></div>' +
        '<div class="process-part" hidden>' +
        '<div class="process-head"><h2></h2><button type="button" class="small">Close</button></div>' +
        '<p class="note process-note"></p>' +
        '<div class="log process-log" tabindex="0"></div>' +
        '<p class="message failed" hidden></p>' +
        '</div>' +
        '<h2>Journal</h2>' +
        '<p class="note service-note"></p>' +
        '<div class="log service-log" tabindex="0"></div>' +
        '<p class="message failed" hidden></p>' +
        '</div>';

    var targetSelect = element.querySelector('select');
    var pageProblem = element.querySelector('.log-problem');
    var managerPart = element.querySelector('.manager-part');
    var servicePart = element.querySelector('.service-part');
    var processPart = element.querySelector('.process-part');
    var unitStatus = element.querySelector('.unit-status');
    var membersNote = element.querySelector('.members-note');
    var membersBody = servicePart.querySelector('tbody');
    var processTitle = processPart.querySelector('h2');
    var processNote = processPart.querySelector('.process-note');
    var serviceNote = servicePart.querySelector('.service-note');

    // Why the journal server cannot be asked, by the name of what asked: one line for the whole view.
    var problems = {};
    // The state of each service in the newest report, by name.
    var states = Object.create(null);
    // The processes in each service's cgroup, by the service's name, once read; why they could not be.
    var members = null;
    var membersProblem = '';
    // The rows of the cgroup PIDs table, by pid.
    var rows = Object.create(null);
    var unitRead = false;

    function setText(target, text) {
        if (target.textContent !== text) {
            target.textContent = text;
        }
    }

    function showMessage(message, text) {
        setText(message, text);
        message.hidden = text === '';
    }

    function shown() {
        return element.parentNode !== null && !element.hidden && !document.hidden;
    }

    function atEnd(box) {
        return box.scrollHeight - box.scrollTop - box.clientHeight <= endSlack;
    }

    function getJson(url) {
        return fetch(url, {credentials: 'same-origin'}).then(function (response) {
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
        });
    }

    function isUnreachable(answer) {
        return answer.status === 0 ||
            (answer.data !== null && typeof answer.data === 'object' && unreachable.indexOf(answer.data.outcome) >= 0);
    }

    function problemText(answer) {
        if (answer.status === 0) {
            return 'No answer from this page\'s server.';
        }
        if (answer.data !== null && typeof answer.data === 'object' && answer.data.error) {
            return answer.data.error;
        }
        var text = answer.text.trim();
        return 'This page\'s server answered ' + answer.status + (text === '' ? '.' : ': ' + text);
    }

    function showProblem() {
        var names = Object.keys(problems);
        var problem = names.length > 0 ? problems[names[0]] : {text: '', detail: ''};
        showMessage(pageProblem, problem.text);
        pageProblem.title = problem.detail;
    }

    function noteReachable(name, answer) {
        if (isUnreachable(answer)) {
            problems[name] = {text: problemText(answer), detail: answer.data !== null ? answer.data.detail || '' : ''};
        } else {
            delete problems[name];
        }
        showProblem();
    }

    // Something the view asks for every pollMs while it is shown, one request at a time. An answer to a request made
    // before the source was started again is dropped.
    function newSource(name, url, take) {
        return {name: name, url: url, take: take, active: false, busy: false, generation: 0};
    }

    function restart(source, active) {
        source.generation += 1;
        source.busy = false;
        source.active = active;
        if (!active) {
            delete problems[source.name];
            showProblem();
        }
    }

    function ask(source) {
        if (!source.active || source.busy || !shown()) {
            return;
        }
        source.busy = true;
        var generation = source.generation;
        getJson(source.url()).then(function (answer) {
            if (generation !== source.generation) {
                return;
            }
            source.busy = false;
            noteReachable(source.name, answer);
            source.take(answer);
        });
    }

    // ---- Journals ----

    function clearBox(journal) {
        while (journal.box.firstChild) {
            journal.box.removeChild(journal.box.firstChild);
        }
        journal.placeholder = null;
    }

    function setPlaceholder(journal, text) {
        clearBox(journal);
        var line = document.createElement('div');
        line.className = 'line none';
        line.textContent = text;
        journal.box.appendChild(line);
        journal.placeholder = line;
    }

    function colourClass(journal, pid) {
        if (typeof pid !== 'number' || pid <= 0) {
            return 'no-pid';
        }
        if (!(pid in journal.colours)) {
            journal.colours[pid] = Object.keys(journal.colours).length % pidColours;
        }
        return 'pid-' + journal.colours[pid];
    }

    // The first answer replaces what is shown; later ones add to it. Lines beyond keptLines leave from the top, and
    // a reader who scrolled up keeps the lines in view.
    function addLines(journal, entries, replace) {
        var box = journal.box;
        if (replace) {
            clearBox(journal);
        } else if (journal.placeholder !== null && entries.length > 0) {
            box.removeChild(journal.placeholder);
            journal.placeholder = null;
        }
        entries.forEach(function (entry) {
            var line = document.createElement('div');
            line.className = 'line ' + colourClass(journal, entry.pid);
            line.textContent = entry.text;
            box.appendChild(line);
        });
        if (box.firstChild === null) {
            setPlaceholder(journal, 'No entries.');
        }

        var height = box.scrollHeight;
        while (box.children.length > keptLines) {
            box.removeChild(box.firstChild);
        }
        if (journal.following) {
            box.scrollTop = box.scrollHeight;
        } else {
            box.scrollTop = Math.max(0, box.scrollTop - (height - box.scrollHeight));
        }
    }

    function journalUrl(journal) {
        var url = 'api/journal?kind=' + encodeURIComponent(journal.kind) +
            '&value=' + encodeURIComponent(journal.value) +
            '&lines=' + (journal.cursor === '' ? firstLines : followLines);
        if (journal.cursor !== '') {
            url += '&cursor=' + encodeURIComponent(journal.cursor);
        }
        return url;
    }

    function takeJournal(journal, answer) {
        var data = answer.data;
        if (!answer.ok || data === null || typeof data !== 'object' || !Array.isArray(data.entries)) {
            showMessage(journal.message, isUnreachable(answer) ? '' : problemText(answer));
            if (!journal.read) {
                setPlaceholder(journal, 'Nothing read yet.');
            }
            return;
        }
        showMessage(journal.message, '');
        addLines(journal, data.entries, journal.cursor === '');
        journal.read = true;
        if (typeof data.cursor === 'string' && data.cursor !== '') {
            journal.cursor = data.cursor;
        }
    }

    function newJournal(name, box) {
        var journal = newSource(name, null, null);
        journal.box = box;
        journal.message = box.nextElementSibling;
        journal.kind = '';
        journal.value = '';
        journal.cursor = '';
        journal.colours = {};
        journal.following = true;
        journal.placeholder = null;
        // Whether anything has been read since the journal was chosen.
        journal.read = false;
        journal.url = function () {
            return journalUrl(journal);
        };
        journal.take = function (answer) {
            takeJournal(journal, answer);
        };
        box.addEventListener('scroll', function () {
            if (shown()) {
                journal.following = atEnd(box);
            }
        });
        return journal;
    }

    function follow(journal, kind, value) {
        journal.kind = kind;
        journal.value = value;
        journal.cursor = '';
        journal.colours = {};
        journal.following = true;
        journal.read = false;
        setPlaceholder(journal, 'Reading the journal...');
        showMessage(journal.message, '');
        restart(journal, true);
        ask(journal);
    }

    var managerJournal = newJournal('manager', element.querySelector('.manager-log'));
    var serviceJournal = newJournal('service', element.querySelector('.service-log'));
    var processJournal = newJournal('process', element.querySelector('.process-log'));

    // ---- The unit's status ----

    // As Göz: the box shows what systemctl printed, or why it could not be read.
    var unitSource = newSource('unit', function () {
        return 'api/unit-status';
    }, function (answer) {
        var data = answer.data;
        var read = answer.ok && data !== null && typeof data === 'object' && typeof data.text === 'string';
        if (!read && isUnreachable(answer)) {
            if (!unitRead) {
                setText(unitStatus, 'Not read yet.');
            }
            return;
        }
        var keep = unitStatus.scrollTop;
        if (read) {
            setText(unitStatus, data.text === '' ? '(empty)' : data.text);
        } else {
            setText(unitStatus, problemText(answer));
        }
        unitStatus.scrollTop = keep;
        unitRead = read;
    });

    // ---- The processes in a service's cgroup ----

    function membersText(name, processes) {
        var cgroup = 'task_' + name;
        if (membersProblem !== '') {
            return {text: membersProblem, problem: true};
        }
        if (members === null) {
            return {text: cgroup + ': reading...', problem: false};
        }
        if (processes !== null) {
            if (processes.length === 0) {
                return {text: cgroup + ' on the manager\'s machine is empty', problem: false};
            }
            return {
                text: cgroup + ' on the manager\'s machine: ' + processes.length +
                    (processes.length === 1 ? ' process' : ' processes'),
                problem: false
            };
        }
        if (aliveStates.indexOf(states[name]) >= 0) {
            return {
                text: cgroup + ' does not exist, though the service runs. Either it has CreateProcessGroup: false, ' +
                    'or the manager could not create the cgroup: it must run as root under its systemd unit, and ' +
                    'its log says why.',
                problem: true
            };
        }
        return {
            text: 'No ' + cgroup + ': the manager creates it when the service starts and removes it when it stops.',
            problem: false
        };
    }

    function openProcess(pid, comm) {
        setText(processTitle, 'Log of ' + (comm || 'pid') + ' (' + pid + ')');
        setText(processNote, 'Everything process ' + pid + ' wrote to the journal: journalctl _PID=' + pid +
            ' on the manager\'s machine.');
        processPart.hidden = false;
        follow(processJournal, 'pid', String(pid));
    }

    function closeProcess() {
        processPart.hidden = true;
        restart(processJournal, false);
    }

    processPart.querySelector('button').addEventListener('click', closeProcess);

    function newRow(pid) {
        var row = document.createElement('tr');
        var cells = {};
        ['comm', 'pid', 'rss', 'cmdline', 'actions'].forEach(function (key) {
            cells[key] = row.appendChild(document.createElement('td'));
        });
        cells.comm.className = 'name';
        cells.pid.className = 'number';
        cells.cmdline.className = 'cmdline';
        cells.actions.className = 'actions';
        var entry = {row: row, cells: cells, comm: ''};
        var button = document.createElement('button');
        button.type = 'button';
        button.className = 'small';
        button.textContent = 'Log';
        button.addEventListener('click', function () {
            openProcess(pid, entry.comm);
        });
        cells.actions.appendChild(button);
        return entry;
    }

    // Rows are changed in place, so a click on Log is not lost to a table drawn again.
    function fillTable(processes) {
        var sorted = processes.slice().sort(function (a, b) {
            return a.pid - b.pid;
        });
        var seen = Object.create(null);
        sorted.forEach(function (process, index) {
            var entry = rows[process.pid];
            if (!entry) {
                entry = rows[process.pid] = newRow(process.pid);
            }
            entry.comm = process.comm;
            setText(entry.cells.comm, process.comm || String(process.pid));
            setText(entry.cells.pid, String(process.pid));
            setText(entry.cells.rss, process.rss === null ? noValue : process.rss);
            entry.cells.rss.className = process.rss === null ? 'number empty' : 'number';
            setText(entry.cells.cmdline, process.cmdline);
            entry.cells.cmdline.title = process.cmdline;
            if (membersBody.children[index] !== entry.row) {
                membersBody.insertBefore(entry.row, membersBody.children[index] || null);
            }
            seen[process.pid] = true;
        });
        Object.keys(rows).forEach(function (pid) {
            if (!seen[pid]) {
                membersBody.removeChild(rows[pid].row);
                delete rows[pid];
            }
        });
    }

    function showMembers() {
        var name = targetSelect.value;
        if (name === managerTarget) {
            return;
        }
        var processes = members !== null && name in members ? members[name] : null;
        var note = membersText(name, processes);
        setText(membersNote, note.text);
        membersNote.className = note.problem ? 'note members-note failed' : 'note members-note';
        fillTable(processes || []);
    }

    var membersSource = newSource('members', function () {
        return 'api/members';
    }, function (answer) {
        var data = answer.data;
        if (answer.ok && data !== null && typeof data === 'object' && Array.isArray(data.cgroups)) {
            members = Object.create(null);
            data.cgroups.forEach(function (cgroup) {
                members[cgroup.name] = cgroup.processes;
            });
            membersProblem = '';
        } else if (!isUnreachable(answer)) {
            members = null;
            membersProblem = problemText(answer);
        }
        showMembers();
    });

    // ---- What is shown ----

    var sources = [unitSource, managerJournal, membersSource, serviceJournal, processJournal];

    function showTarget() {
        var target = targetSelect.value;
        var manager = target === managerTarget;
        managerPart.hidden = !manager;
        servicePart.hidden = manager;
        closeProcess();
        if (manager) {
            restart(serviceJournal, false);
            restart(membersSource, false);
            restart(unitSource, true);
            ask(unitSource);
            follow(managerJournal, 'manager', '');
            return;
        }
        restart(managerJournal, false);
        restart(unitSource, false);
        setText(serviceNote, 'Everything the processes in task_' + target + ' wrote to the journal, read on the ' +
            'manager\'s machine.');
        showMembers();
        restart(membersSource, true);
        ask(membersSource);
        follow(serviceJournal, 'service', target);
    }

    targetSelect.addEventListener('change', showTarget);

    // The services to choose from are those of the newest report, in its order. One chosen that has left the report
    // stays, so the view does not change under the reader.
    function showChoices(names) {
        var chosen = targetSelect.value;
        var wanted = [managerTarget].concat(names);
        if (wanted.indexOf(chosen) < 0) {
            wanted.push(chosen);
        }
        var same = targetSelect.options.length === wanted.length && wanted.every(function (name, index) {
            return targetSelect.options[index].value === name;
        });
        if (same) {
            return;
        }
        while (targetSelect.options.length > 1) {
            targetSelect.remove(1);
        }
        wanted.slice(1).forEach(function (name) {
            var option = document.createElement('option');
            option.value = name;
            option.textContent = name;
            targetSelect.appendChild(option);
        });
        targetSelect.value = chosen;
    }

    window.Goz.on('report', function (report) {
        states = Object.create(null);
        report.services.forEach(function (service) {
            states[service.name] = service.state;
        });
        showChoices(report.services.map(function (service) {
            return service.name;
        }));
        showMembers();
    });

    function tick() {
        sources.forEach(function (source) {
            ask(source);
        });
    }

    // Shown again: a journal that followed the newest line goes back to it, and everything is asked for at once.
    function showAgain() {
        if (!shown()) {
            return;
        }
        [managerJournal, serviceJournal, processJournal].forEach(function (journal) {
            if (journal.following) {
                journal.box.scrollTop = journal.box.scrollHeight;
            }
        });
        tick();
    }

    window.addEventListener('hashchange', function () {
        // After the frame has shown the chosen view.
        window.setTimeout(showAgain, 0);
    });
    document.addEventListener('visibilitychange', showAgain);

    // After the frame's own start, which puts the view in the page.
    window.addEventListener('load', function () {
        showTarget();
        window.setInterval(tick, pollMs);
    });

    window.Goz.addView({id: 'logs', title: 'Logs', element: element});
}());
