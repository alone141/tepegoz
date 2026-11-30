// The Recording view: records logs into files on the manager's machine, and downloads them. The gateway records
// with no page open; this view starts and stops a recording and lists the files. Written for Firefox 75.
(function () {
    'use strict';

    var noValue = '-';
    var managerKey = 'manager';
    var serviceKey = 'service:';

    var element = document.createElement('section');
    element.className = 'view records';
    element.innerHTML =
        '<p class="note">Choose what to record and press Start. From then on the new lines of each journal go ' +
        'into a file of its own on the manager\'s machine, until Stop is pressed here or on another page. ' +
        'Recording goes on with no page open.</p>' +
        '<p class="note records-off" hidden>Recording is off. To turn it on, start tepegoz web with ' +
        '--records DIR: the recordings then go into DIR on the manager\'s machine.</p>' +
        '<div class="scroll"><table class="records-choice"><thead><tr>' +
        '<th scope="col">Journal</th><th scope="col" class="number">Lines</th><th scope="col">File</th>' +
        '</tr></thead><tbody></tbody></table></div>' +
        '<p class="records-state" role="status"></p>' +
        '<div class="form-buttons">' +
        '<button type="button" class="secondary records-stop">Stop</button>' +
        '<button type="button" class="primary records-start">Start</button>' +
        '</div>' +
        '<p class="message" role="status" hidden></p>' +
        '<h2 class="records-heading">Recordings</h2>' +
        '<div class="scroll"><table><thead><tr>' +
        '<th scope="col">Recording</th><th scope="col">File</th><th scope="col" class="number">Size</th>' +
        '<th scope="col">Started by</th><th scope="col">Ended</th>' +
        '</tr></thead><tbody class="records-list"></tbody></table></div>' +
        '<p class="empty-list records-none">No recordings yet.</p>';
    var off = element.querySelector('.records-off');
    var choiceBody = element.querySelector('.records-choice').tBodies[0];
    var stateText = element.querySelector('.records-state');
    var startButton = element.querySelector('.records-start');
    var stopButton = element.querySelector('.records-stop');
    var message = element.querySelector('.message');
    var list = element.querySelector('.records-list');
    var none = element.querySelector('.records-none');

    // The newest state the gateway sent, the services of the newest report, and what is ticked, by row key.
    var state = null;
    var services = [];
    var ticked = {};
    // A start or stop waits for the gateway's answer.
    var busy = false;
    // The row of each journal, by key.
    var rows = {};

    function setText(element, text) {
        if (element.textContent !== text) {
            element.textContent = text;
        }
    }

    function showMessage(text, failed) {
        setText(message, text);
        message.className = failed ? 'message failed' : 'message';
        message.hidden = text === '';
    }

    function sizeText(bytes) {
        var units = ['KB', 'MB', 'GB'];
        var value = bytes;
        var unit = -1;
        while (value >= 1024 && unit < units.length - 1) {
            value /= 1024;
            unit += 1;
        }
        return unit < 0 ? bytes + ' bytes' : value.toFixed(1) + ' ' + units[unit];
    }

    function timeText(ms) {
        return new Date(ms).toLocaleString();
    }

    function running() {
        return state && state.running ? state.running : null;
    }

    function keyOf(journal) {
        return journal.manager ? managerKey : serviceKey + journal.name;
    }

    // The manager first, then the services the manager reports and those the running recording follows, by name.
    function journals() {
        var names = services.slice();
        var current = running();
        if (current) {
            current.journals.forEach(function (journal) {
                if (!journal.manager && names.indexOf(journal.name) < 0) {
                    names.push(journal.name);
                }
            });
        }
        names.sort();
        return [{key: managerKey, manager: true, name: 'The manager'}].concat(names.map(function (name) {
            return {key: serviceKey + name, manager: false, name: name};
        }));
    }

    function recordedJournal(key) {
        var current = running();
        var found = null;
        if (current) {
            current.journals.forEach(function (journal) {
                if (keyOf(journal) === key) {
                    found = journal;
                }
            });
        }
        return found;
    }

    function newRow(key, name) {
        var row = document.createElement('tr');
        var nameCell = row.appendChild(document.createElement('td'));
        var label = nameCell.appendChild(document.createElement('label'));
        var box = label.appendChild(document.createElement('input'));
        box.type = 'checkbox';
        label.appendChild(document.createTextNode(name));
        box.addEventListener('change', function () {
            ticked[key] = box.checked;
            showButtons();
        });
        var lines = row.appendChild(document.createElement('td'));
        lines.className = 'number';
        var file = row.appendChild(document.createElement('td'));
        return {row: row, box: box, lines: lines, file: file};
    }

    function showChoice() {
        var enabled = state !== null && state.enabled;
        var current = running();
        var seen = {};
        journals().forEach(function (journal, index) {
            var entry = rows[journal.key];
            if (!entry) {
                entry = rows[journal.key] = newRow(journal.key, journal.name);
            }
            if (choiceBody.children[index] !== entry.row) {
                choiceBody.insertBefore(entry.row, choiceBody.children[index] || null);
            }
            seen[journal.key] = true;

            var recorded = recordedJournal(journal.key);
            entry.box.checked = current ? recorded !== null : ticked[journal.key] === true;
            entry.box.disabled = !enabled || current !== null || busy;
            setText(entry.lines, recorded ? String(recorded.lines) : '');
            setText(entry.file, recorded ? (recorded.error !== null ? recorded.error : recorded.file) : '');
            entry.file.className = recorded && recorded.error !== null ? 'missed' : '';
        });
        Object.keys(rows).forEach(function (key) {
            if (!seen[key]) {
                choiceBody.removeChild(rows[key].row);
                delete rows[key];
            }
        });
    }

    function chosen() {
        var choice = {manager: ticked[managerKey] === true, services: []};
        services.forEach(function (name) {
            if (ticked[serviceKey + name] === true) {
                choice.services.push(name);
            }
        });
        return choice;
    }

    function showButtons() {
        var enabled = state !== null && state.enabled;
        var current = running();
        var choice = chosen();
        startButton.disabled = !enabled || current !== null || busy || (!choice.manager && choice.services.length === 0);
        stopButton.disabled = current === null || busy;
    }

    function showState() {
        var current = running();
        off.hidden = state === null || state.enabled;
        if (state === null) {
            setText(stateText, 'Waiting for the gateway');
        } else if (!state.enabled) {
            setText(stateText, '');
        } else if (current) {
            setText(stateText, 'Recording ' + current.id + ' since ' + timeText(current.startedMs) + ', started by ' +
                current.startedBy + ', into ' + state.folder + '. It stops by itself at ' + sizeText(state.maxBytes) +
                '.');
        } else {
            setText(stateText, 'Not recording. Recordings go into ' + state.folder + ' and stop by themselves at ' +
                sizeText(state.maxBytes) + '.');
        }
    }

    function link(recording, file) {
        var anchor = document.createElement('a');
        anchor.href = 'api/records/' + encodeURIComponent(recording.id) + '/' + encodeURIComponent(file.name);
        anchor.setAttribute('download', file.name);
        anchor.textContent = file.name;
        return anchor;
    }

    function endedText(recording) {
        if (recording.running) {
            return 'recording';
        }
        return recording.ended !== null ? recording.ended : noValue;
    }

    function showList() {
        while (list.firstChild) {
            list.removeChild(list.firstChild);
        }
        var recordings = state ? state.recordings : [];
        recordings.forEach(function (recording) {
            var files = recording.files.length > 0 ? recording.files : [null];
            files.forEach(function (file) {
                var row = list.appendChild(document.createElement('tr'));
                var cells = [];
                for (var i = 0; i < 5; i += 1) {
                    cells.push(row.appendChild(document.createElement('td')));
                }
                cells[0].textContent = recording.id;
                if (file) {
                    cells[1].appendChild(link(recording, file));
                    cells[2].textContent = sizeText(file.bytes);
                } else {
                    cells[1].textContent = 'no files';
                    cells[1].className = 'empty';
                }
                cells[2].className = 'number';
                cells[3].textContent = recording.startedBy !== null ? recording.startedBy : noValue;
                cells[4].textContent = endedText(recording);
            });
        });
        none.hidden = recordings.length > 0;
    }

    function show() {
        showChoice();
        showButtons();
        showState();
        showList();
    }

    function answerText(answer) {
        if (answer.data && answer.data.text) {
            return answer.data.text;
        }
        if (answer.data && answer.data.error) {
            return answer.data.error;
        }
        return answer.text.trim();
    }

    function send(url, body, waiting) {
        busy = true;
        show();
        showMessage(waiting, false);
        window.Goz.send('POST', url, body).then(function (answer) {
            busy = false;
            showMessage(answerText(answer), !answer.ok);
            show();
        });
    }

    startButton.addEventListener('click', function () {
        send('api/records/start', chosen(), 'Starting a recording');
    });

    stopButton.addEventListener('click', function () {
        var current = running();
        if (current === null || !window.confirm('Stop recording ' + current.id + ', which ' + current.startedBy +
            ' started? Its files stay.')) {
            return;
        }
        send('api/records/stop', undefined, 'Stopping the recording: its journals are read once more');
    });

    window.Goz.on('records', function (data) {
        state = data;
        show();
    });

    window.Goz.on('report', function (report) {
        var names = report.services.map(function (service) {
            return service.name;
        });
        if (names.join('\n') !== services.join('\n')) {
            services = names;
            show();
        }
    });

    // The stream sends the state as it changes. With recording off it sends none, so the page asks once.
    fetch('api/records', {credentials: 'same-origin'}).then(function (response) {
        return response.json();
    }).then(function (data) {
        if (state === null) {
            state = data;
            show();
        }
    }, function () {
        // The stream's state comes instead, or the frame says that this page's server does not answer.
    });

    show();
    window.Goz.addView({id: 'records', title: 'Recording', element: element});
}());
