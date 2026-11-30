// The Registry view: the services the manager has and where each is defined, and Add, Edit, Duplicate and Remove
// through the manager's service registry, as Göz's service dialog does. Written for Firefox 75.
// The manager checks every change. This file fills the form, builds the request and shows what the manager answered.
(function () {
    'use strict';

    // While the view is shown, the list is asked for again this often, and after each change.
    var refreshMs = 5000;
    var nameKey = 'ProcessName';
    var executableKey = 'ExecutablePath';
    var argsKey = 'Args';
    var cwdKey = 'Cwd';
    var dependsKey = 'DependsOn';
    var environmentKey = 'EnvironmentVariables';
    // Older spellings the manager still reads. The form reads them, and writes the new one only for a changed value.
    var aliases = {EnvironmentVariables: ['EnviromentVariables']};
    var namePattern = /^[A-Za-z0-9_.-]{1,31}$/;
    var reservedNames = ['pm', 'all', 'BPM', 'PMC', 'GUI', 'WEB'];
    // As Python's shlex.quote: an argument with any other character is quoted.
    var unsafeInArgument = /[^\w@%+=:,.\/-]/;
    var blank = /[ \t\r\n]/;
    var wholeNumber = /^[0-9]+$/;
    var decimalNumber = /^[+-]?([0-9]+\.?[0-9]*|\.[0-9]+)([eE][+-]?[0-9]+)?$/;
    var addMode = 'add';
    var editMode = 'edit';
    var duplicateMode = 'duplicate';
    var defaultPrefix = 'Default: ';
    var noServer = 'No answer from this page\'s server';

    // The single-value keys of the Advanced part, with the manager's defaults (docs/USAGE.md).
    var advancedFields = [
        {key: 'WorkMode', label: 'Work mode', kind: 'choice', fallback: 'the manager\'s Mode',
            choices: ['Auto', 'Manual'],
            tip: 'Auto: started with the manager and restarted by the restart mode. Manual: waits for a start command'},
        {key: 'RestartMode', label: 'Restart mode', kind: 'choice', fallback: 'OnFailure',
            choices: ['Never', 'OnFailure', 'Always', 'UnlessStopped'], tip: 'Which exits are restarted'},
        {key: 'MaxRestarts', label: 'Max restarts', kind: 'int', fallback: '5',
            tip: 'Restarts in a row before the manager gives up (0-1000)'},
        {key: 'RestartDelayMs', label: 'Restart delay (ms)', kind: 'int', fallback: '1000',
            tip: 'Wait after an exit before the first restart'},
        {key: 'BackoffMultiplier', label: 'Backoff multiplier', kind: 'float', fallback: '2.0',
            tip: 'Each further restart in a row waits this many times longer (1.0-10.0), at most 5 minutes'},
        {key: 'RestartResetMs', label: 'Reset after (ms)', kind: 'int', fallback: '60000',
            tip: 'A run at least this long starts the count of restarts in a row again'},
        {key: 'CheckHealth', label: 'Health check', kind: 'bool', fallback: 'off',
            tip: 'The service sends heartbeats, and missing ones mark it Unhealthy'},
        {key: 'GracePeriodMs', label: 'Grace period (ms)', kind: 'int', fallback: '5000',
            tip: 'After a start, heartbeats are not checked for this long'},
        {key: 'HeartbeatPeriodMs', label: 'Heartbeat period (ms)', kind: 'int', fallback: '1000',
            tip: 'How often the service sends a heartbeat'},
        {key: 'MissedHeartbeatThreshold', label: 'Missed beats allowed', kind: 'int', fallback: '5',
            tip: 'Heartbeat periods without one before the service is Unhealthy (1-1000)'},
        {key: 'StdioMode', label: 'Output', kind: 'choice', fallback: 'Inherit',
            choices: ['Inherit', 'Pipe', 'File', 'NullDevice'], tip: 'Where stdout and stderr go'},
        {key: 'StdioFilePath', label: 'Output file', kind: 'text', fallback: '/tmp/output.txt',
            tip: 'The file, with output File, on the manager\'s machine. Its folder must exist'},
        {key: 'StdioAppend', label: 'Append to the file', kind: 'bool', fallback: 'off',
            tip: 'With output File: add to the file instead of starting it again at each start'}
    ];
    var sections = [
        {title: 'Running', keys: ['WorkMode']},
        {title: 'Restarts', keys: ['RestartMode', 'MaxRestarts', 'RestartDelayMs', 'BackoffMultiplier',
            'RestartResetMs']},
        {title: 'Health check', keys: ['CheckHealth', 'GracePeriodMs', 'HeartbeatPeriodMs',
            'MissedHeartbeatThreshold']},
        {title: 'Output', keys: ['StdioMode', 'StdioFilePath', 'StdioAppend']}
    ];
    var boolChoices = [{value: 'true', text: 'Yes'}, {value: 'false', text: 'No'}];
    var fieldsByKey = {};
    advancedFields.forEach(function (field) {
        fieldsByKey[field.key] = field;
    });
    var advancedKeys = advancedFields.map(function (field) {
        return field.key;
    }).concat([dependsKey, environmentKey]);
    // Every key the form shows. Edit and Duplicate keep every other key of a definition as it was.
    var formKeys = [executableKey, argsKey, cwdKey].concat(advancedKeys);

    // ── what a definition says, and the form's texts for it ──────────────────────────────────────────────────────

    function has(object, key) {
        return object !== null && typeof object === 'object' && Object.prototype.hasOwnProperty.call(object, key);
    }

    function isMapping(value) {
        return value !== null && typeof value === 'object' && !Array.isArray(value);
    }

    function sameValue(a, b) {
        return JSON.stringify(a) === JSON.stringify(b);
    }

    // A single value of a definition, as the form shows it.
    function valueText(value) {
        if (value === null || value === undefined) {
            return '';
        }
        if (value === true || value === false) {
            return value ? 'true' : 'false';
        }
        if (typeof value === 'object') {
            return JSON.stringify(value);
        }
        return String(value);
    }

    function spellings(key) {
        return [key].concat(aliases[key] || []);
    }

    // {spelling, value} of a key the definition has, under its name or an older one; null when it has neither.
    function find(definition, key) {
        var names = spellings(key);
        for (var i = 0; i < names.length; i += 1) {
            if (has(definition, names[i])) {
                return {spelling: names[i], value: definition[names[i]]};
            }
        }
        return null;
    }

    function partsOf(text, separator) {
        return text.split(separator).map(function (part) {
            return part.trim();
        }).filter(function (part) {
            return part !== '';
        });
    }

    // Args and DependsOn: a list, or one text that the manager splits at spaces.
    function listOf(value) {
        if (Array.isArray(value)) {
            return value.map(valueText);
        }
        return partsOf(valueText(value), ' ');
    }

    function assignment(text) {
        var at = text.indexOf('=');
        return at < 0 ? [text, ''] : [text.slice(0, at), text.slice(at + 1)];
    }

    // EnvironmentVariables: a mapping, a list of NAME=VALUE, or one text of them that the manager splits at ';'.
    function environmentPairs(value) {
        if (isMapping(value)) {
            return Object.keys(value).map(function (key) {
                return [key, valueText(value[key])];
            });
        }
        if (Array.isArray(value)) {
            return value.map(function (item) {
                return assignment(valueText(item));
            });
        }
        if (typeof value === 'string') {
            return partsOf(value, ';').map(assignment);
        }
        return [];
    }

    // The arguments typed on one line, split as a POSIX shell splits them, as Python's shlex.split does: blanks
    // separate words, '...' keeps everything, "..." keeps everything but \" and \\, and \ outside quotes keeps the
    // character after it. Throws an Error that says why for an open quote.
    function splitArgs(text) {
        var words = [];
        var word = '';
        var inWord = false;
        var closed = false;
        var end = 0;
        var c = '';
        var i = 0;
        while (i < text.length) {
            c = text.charAt(i);
            if (blank.test(c)) {
                if (inWord) {
                    words.push(word);
                    word = '';
                    inWord = false;
                }
                i += 1;
            } else if (c === '\'') {
                end = text.indexOf('\'', i + 1);
                if (end < 0) {
                    throw new Error('cannot split the arguments: no closing quotation');
                }
                word += text.slice(i + 1, end);
                inWord = true;
                i = end + 1;
            } else if (c === '"') {
                closed = false;
                i += 1;
                while (i < text.length) {
                    c = text.charAt(i);
                    if (c === '"') {
                        closed = true;
                        i += 1;
                        break;
                    }
                    if (c === '\\' && (text.charAt(i + 1) === '"' || text.charAt(i + 1) === '\\')) {
                        word += text.charAt(i + 1);
                        i += 2;
                    } else {
                        word += c;
                        i += 1;
                    }
                }
                if (!closed) {
                    throw new Error('cannot split the arguments: no closing quotation');
                }
                inWord = true;
            } else if (c === '\\') {
                if (i + 1 >= text.length) {
                    throw new Error('cannot split the arguments: no character after the last \\');
                }
                word += text.charAt(i + 1);
                inWord = true;
                i += 2;
            } else {
                word += c;
                inWord = true;
                i += 1;
            }
        }
        if (inWord) {
            words.push(word);
        }
        return words;
    }

    function quoteArg(arg) {
        if (arg === '') {
            return '\'\'';
        }
        if (!unsafeInArgument.test(arg)) {
            return arg;
        }
        return '\'' + arg.split('\'').join('\'"\'"\'') + '\'';
    }

    // One line that splitArgs turns back into the arguments.
    function joinArgs(args) {
        return args.map(quoteArg).join(' ');
    }

    // What the dialog shows, as texts: '' for a key that is not set.
    function emptyForm() {
        var values = {};
        [executableKey, argsKey, cwdKey].forEach(function (key) {
            values[key] = '';
        });
        advancedFields.forEach(function (field) {
            values[field.key] = '';
        });
        return {name: '', values: values, depends: [], environment: []};
    }

    function formFromDefinition(definition, name) {
        var form = emptyForm();
        var source = isMapping(definition) ? definition : {};
        form.name = name;
        [executableKey, cwdKey].concat(advancedFields.map(function (field) {
            return field.key;
        })).forEach(function (key) {
            var found = find(source, key);
            form.values[key] = found ? valueText(found.value) : '';
        });
        var args = find(source, argsKey);
        form.values[argsKey] = args ? joinArgs(listOf(args.value)) : '';
        var depends = find(source, dependsKey);
        form.depends = depends ? listOf(depends.value) : [];
        var environment = find(source, environmentKey);
        form.environment = environment ? environmentPairs(environment.value) : [];
        return form;
    }

    // The keys of a definition the form does not show; Edit and Duplicate keep them as they are.
    function otherKeys(definition) {
        var shown = formKeys.concat([nameKey]);
        Object.keys(aliases).forEach(function (key) {
            shown = shown.concat(aliases[key]);
        });
        return Object.keys(isMapping(definition) ? definition : {}).filter(function (key) {
            return shown.indexOf(key) < 0;
        });
    }

    function advancedSet(form) {
        var count = advancedFields.filter(function (field) {
            return form.values[field.key] !== '';
        }).length;
        return count + (form.depends.length > 0 ? 1 : 0) + (form.environment.length > 0 ? 1 : 0);
    }

    // The JSON value of a typed text: {value}, or {problem} with a short reason.
    function scalar(kind, text) {
        if (kind === 'int') {
            return wholeNumber.test(text) ? {value: parseInt(text, 10)} : {problem: 'a whole number, 0 or more'};
        }
        if (kind === 'float') {
            return decimalNumber.test(text) && isFinite(Number(text)) ? {value: Number(text)} :
                {problem: 'a number, like 2.0'};
        }
        if (kind === 'bool') {
            return text === 'true' || text === 'false' ? {value: text === 'true'} : {problem: 'true or false'};
        }
        return {value: text};
    }

    // Whether a value the form made says what the definition's value says, in whatever form that one has.
    function same(key, kind, old, value) {
        if (key === argsKey || key === dependsKey) {
            return sameValue(listOf(old), value);
        }
        if (key === environmentKey) {
            var pairs = environmentPairs(old);
            return pairs.length === Object.keys(value).length && pairs.every(function (pair) {
                return has(value, pair[0]) && value[pair[0]] === pair[1];
            });
        }
        if (kind === 'float') {
            return valueText(old) !== '' && Number(valueText(old)) === value;
        }
        return valueText(old) === valueText(value);
    }

    // The definition to send, and the problems found in the form: key -> reason. base is the definition the form
    // was filled from (Edit, Duplicate): every key the form does not show is kept as it was, and a key it shows but
    // that was not changed keeps its value as written. ProcessName is left out: the manager sets it from the name.
    function buildDefinition(form, base) {
        var problems = {};
        var produced = {};
        var source = isMapping(base) ? base : {};

        [executableKey, cwdKey].forEach(function (key) {
            var text = form.values[key].trim();
            produced[key] = text === '' ? null : text;
        });
        if (produced[executableKey] === null) {
            problems[executableKey] = 'The executable is required';
        }

        var argsText = form.values[argsKey].trim();
        try {
            var args = argsText === '' ? [] : splitArgs(argsText);
            produced[argsKey] = args.length > 0 ? args : null;
        } catch (e) {
            problems[argsKey] = e.message;
            produced[argsKey] = null;
        }

        advancedFields.forEach(function (field) {
            var text = form.values[field.key].trim();
            if (text === '') {
                produced[field.key] = null;
                return;
            }
            var old = find(source, field.key);
            if (old !== null && old.value !== null && valueText(old.value) === text) {
                // Shown and left as it was: kept as written, even a value the form would refuse.
                produced[field.key] = old.value;
                return;
            }
            var read = scalar(field.kind, text);
            if (has(read, 'problem')) {
                problems[field.key] = read.problem;
                produced[field.key] = null;
            } else {
                produced[field.key] = read.value;
            }
        });

        var depends = form.depends.filter(function (name) {
            return name !== '';
        });
        produced[dependsKey] = depends.length > 0 ? depends : null;

        var environment = {};
        var variables = 0;
        form.environment.forEach(function (pair) {
            var key = pair[0].trim();
            var value = pair[1];
            if (key === '' && value === '') {
                return;
            }
            if (key === '') {
                problems[environmentKey] = 'A variable needs a name';
            } else if (key.indexOf('=') >= 0 || /\s/.test(key)) {
                problems[environmentKey] = '\'' + key + '\': a name has no \'=\' and no spaces';
            } else if (has(environment, key)) {
                problems[environmentKey] = key + ' is set twice';
            } else {
                environment[key] = value;
                variables += 1;
            }
        });
        produced[environmentKey] = variables > 0 ? environment : null;

        var definition = isMapping(base) ? JSON.parse(JSON.stringify(base)) : {};
        delete definition[nameKey];
        formKeys.forEach(function (key) {
            var value = produced[key];
            var kind = has(fieldsByKey, key) ? fieldsByKey[key].kind : 'text';
            var old = find(definition, key);
            if (old !== null && value !== null && same(key, kind, old.value, value)) {
                return; // unchanged: kept as it was written
            }
            spellings(key).forEach(function (spelling) {
                delete definition[spelling];
            });
            if (value !== null) {
                definition[key] = value;
            }
        });
        return {definition: definition, problems: problems};
    }

    // An edit as the keys to set and to unset. A key that was not changed is not sent, so the manager keeps it
    // exactly as its file has it, which a value read into the browser and written back would not always be.
    function changesFrom(base, definition) {
        var set = {};
        var count = 0;
        Object.keys(definition).forEach(function (key) {
            if (!has(base, key) || !sameValue(base[key], definition[key])) {
                set[key] = definition[key];
                count += 1;
            }
        });
        var unset = Object.keys(base).filter(function (key) {
            return key !== nameKey && !has(definition, key);
        });
        return {set: set, count: count, unset: unset};
    }

    // Why a name cannot name a registered service, or '' when it can. The manager checks it again.
    function checkName(name) {
        if (name === '') {
            return 'A name is required';
        }
        if (!namePattern.test(name)) {
            return '1 to 31 letters, digits, _, - and .';
        }
        if (name.charAt(0) === '.') {
            return 'A name cannot start with a dot';
        }
        if (reservedNames.indexOf(name) >= 0) {
            return 'pm, all, BPM, PMC, GUI and WEB are reserved';
        }
        return '';
    }

    var keyPatterns = formKeys.map(function (key) {
        return {key: key, pattern: new RegExp('\\b(' + spellings(key).join('|') + ')\\b')};
    }).concat([{key: dependsKey, pattern: /\bdependency\b|\bdepends on\b/i}]);

    // A refusal without problems that is about the name itself: missing, invalid, reserved, or taken already.
    function namesTheName(message, name) {
        if (message === 'the service needs a name') {
            return true;
        }
        var words = ['is reserved', 'is registered already', 'defines', 'is not a name', 'bytes'];
        return message.indexOf('\'' + name + '\'') >= 0 && words.some(function (word) {
            return message.indexOf(word) >= 0;
        });
    }

    // The manager's problems, by the form key each one names: 'name' for the name, '' for the rest.
    function problemFields(message, problems, name) {
        var fields = {};
        problems.forEach(function (problem) {
            var keys = [];
            keyPatterns.forEach(function (entry) {
                if (entry.pattern.test(problem) && keys.indexOf(entry.key) < 0) {
                    keys.push(entry.key);
                }
            });
            (keys.length > 0 ? keys : ['']).forEach(function (key) {
                fields[key] = (fields[key] || []).concat([problem]);
            });
        });
        if (problems.length === 0 && name !== '' && namesTheName(message, name)) {
            fields.name = (fields.name || []).concat([message]);
        }
        return fields;
    }

    // The services a refused remove names as needing the one removed; none when it was refused for anything else.
    function dependentsOf(problems, name) {
        var suffix = ' depends on \'' + name + '\'';
        var dependents = problems.filter(function (problem) {
            return problem.length > suffix.length && problem.slice(-suffix.length) === suffix;
        }).map(function (problem) {
            return problem.slice(0, -suffix.length);
        });
        return dependents.length > 0 && dependents.length === problems.length ? dependents : [];
    }

    // ── talking to the gateway ────────────────────────────────────────────────────────────────────────────────

    function capitalized(text) {
        return text.charAt(0).toUpperCase() + text.slice(1);
    }

    function setText(target, text) {
        if (target.textContent !== text) {
            target.textContent = text;
        }
    }

    function clear(target) {
        while (target.firstChild) {
            target.removeChild(target.firstChild);
        }
    }

    // A GET needs no name. Resolves to {ok, status, data, text} as Goz.send does.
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
        }, function () {
            return {ok: false, status: 0, data: null, text: noServer};
        });
    }

    // What to tell the person about an answer: the gateway's or the registry's message, or the server's text.
    function answerMessage(answer) {
        if (answer.data && typeof answer.data.message === 'string' && answer.data.message !== '') {
            return capitalized(answer.data.message);
        }
        var text = answer.text ? answer.text.trim() : '';
        return text !== '' ? text : noServer;
    }

    function problemsOf(answer) {
        return answer.data && Array.isArray(answer.data.problems) ? answer.data.problems.map(String) : [];
    }

    function answeredOk(answer) {
        return answer.data !== null && answer.data.status === 'ok';
    }

    // ── the view ──────────────────────────────────────────────────────────────────────────────────────────────

    var element = document.createElement('section');
    element.className = 'view registry';
    element.innerHTML =
        '<div class="registry-bar">' +
        '<button type="button" class="primary add-service" disabled>Add service…</button>' +
        '<p class="note folder" hidden></p>' +
        '</div>' +
        '<p class="message failed remote-note" hidden></p>' +
        '<p class="message failed unavailable" hidden></p>' +
        '<div class="scroll"><table><thead><tr>' +
        '<th scope="col">Name</th><th scope="col">Origin</th><th scope="col">State</th>' +
        '<th scope="col" class="number">PID</th><th scope="col">File</th><th scope="col"></th>' +
        '</tr></thead><tbody></tbody></table></div>' +
        '<p class="empty-list" hidden>The manager has no services.</p>' +
        '<p class="note restart-note" hidden>* restart to apply: a changed definition takes effect at the ' +
        'service\'s next start</p>' +
        '<ul class="note skipped-list" hidden></ul>' +
        '<p class="message view-message" role="status" hidden></p>' +
        '<ul class="message-problems" hidden></ul>';
    var addButton = element.querySelector('.add-service');
    var folderNote = element.querySelector('.folder');
    var remoteNote = element.querySelector('.remote-note');
    var unavailableNote = element.querySelector('.unavailable');
    var body = element.querySelector('tbody');
    var emptyList = element.querySelector('.empty-list');
    var restartNote = element.querySelector('.restart-note');
    var skippedList = element.querySelector('.skipped-list');
    var viewMessage = element.querySelector('.view-message');
    var viewProblems = element.querySelector('.message-problems');

    var state = {
        // The services of the last list, in its order; null while the registry gives none.
        services: null,
        folder: '',
        // Whether this browser may change anything: from another machine only with RemoteRegistration: true.
        changes: {allowed: false, message: ''},
        // Why there is no list.
        unavailable: 'Waiting for the service registry\'s answer',
        // What the table shows now, so that it is drawn again only when that changes.
        drawn: '',
        listing: false,
        again: false
    };

    function fillList(list, texts) {
        clear(list);
        texts.forEach(function (text) {
            list.appendChild(document.createElement('li')).textContent = text;
        });
        list.hidden = texts.length === 0;
    }

    function showMessage(text, failed, problems) {
        setText(viewMessage, text);
        viewMessage.className = failed ? 'message view-message failed' : 'message view-message';
        viewMessage.hidden = text === '';
        fillList(viewProblems, problems || []);
    }

    function stateWord(service) {
        if (service.loaded === true) {
            return String(service.state);
        }
        return service.problem ? 'Skipped' : 'Disabled';
    }

    function stateClass(service) {
        if (service.problem && service.loaded !== true) {
            return 'missed';
        }
        if (service.loaded !== true) {
            return 'empty';
        }
        return 'state state-' + String(service.state).toLowerCase();
    }

    function remoteReason() {
        return state.changes.allowed ? '' : capitalized(state.changes.message);
    }

    // Each action for one service: {enabled, why}.
    function actionsFor(service) {
        var name = service.name;
        var file = service.file || 'its file';
        var remote = remoteReason();
        var actions = {};
        if (service.problem) {
            actions.duplicate = {enabled: false,
                why: file + ' was skipped, so there is no definition to copy: ' + service.problem};
        } else if (remote !== '') {
            actions.duplicate = {enabled: false, why: remote};
        } else {
            actions.duplicate = {enabled: true, why: 'A new service, filled from the definition of ' + name};
        }
        if (service.origin !== 'registered') {
            var why = name + ' is defined in the main file ' + file + '; only an edit of that file changes it';
            actions.edit = {enabled: false, why: why};
            actions.remove = {enabled: false, why: why};
            return actions;
        }
        actions.edit = {enabled: true, why: remote !== '' ?
            'See the definition of ' + name + '; it cannot be changed from here' :
            'Change the definition of ' + name + ' in ' + file};
        actions.remove = remote !== '' ? {enabled: false, why: remote} :
            {enabled: true, why: 'Remove ' + name + ': the manager deletes ' + file + ' and stops the service'};
        return actions;
    }

    function rowFor(service) {
        var row = document.createElement('tr');
        var alive = typeof service.pid === 'number' && service.pid > 0;
        var marks = (service.restartToApply === true ? ' *' : '') + (service.problem ? ' !' : '');
        [
            {text: service.name + marks, className: 'name'},
            {text: service.origin === 'registered' ? 'Registered' : 'Main file', className: ''},
            {text: stateWord(service), className: stateClass(service)},
            {text: alive ? String(service.pid) : '-', className: alive ? 'number' : 'number empty'},
            {text: service.file || '', className: 'file'}
        ].forEach(function (cell) {
            var td = row.appendChild(document.createElement('td'));
            td.textContent = cell.text;
            td.className = cell.className;
        });
        var cell = row.appendChild(document.createElement('td'));
        cell.className = 'actions';
        var actions = actionsFor(service);
        [['edit', 'Edit…'], ['duplicate', 'Duplicate…'], ['remove', 'Remove…']].forEach(function (pair) {
            var button = cell.appendChild(document.createElement('button'));
            button.type = 'button';
            button.className = 'small';
            button.textContent = pair[1];
            button.disabled = !actions[pair[0]].enabled;
            button.title = actions[pair[0]].why;
            button.addEventListener('click', function () {
                act(pair[0], service);
            });
        });
        return row;
    }

    function render() {
        var drawn = JSON.stringify([state.services, state.folder, state.changes, state.unavailable]);
        if (drawn === state.drawn) {
            return;
        }
        state.drawn = drawn;

        var services = state.services || [];
        var addWhy = state.services === null ? capitalized(state.unavailable) : remoteReason();
        addButton.disabled = addWhy !== '';
        addButton.title = addWhy !== '' ? addWhy : 'Register a new service with the manager';
        setText(folderNote, state.folder !== '' ? 'Registered services are files in ' + state.folder : '');
        folderNote.hidden = state.folder === '';
        setText(remoteNote, state.services !== null ? remoteReason() : '');
        remoteNote.hidden = state.services === null || state.changes.allowed;
        setText(unavailableNote, state.services === null ? capitalized(state.unavailable) : '');
        unavailableNote.hidden = state.services !== null;

        clear(body);
        services.forEach(function (service) {
            body.appendChild(rowFor(service));
        });
        emptyList.hidden = state.services === null || services.length > 0;
        restartNote.hidden = !services.some(function (service) {
            return service.restartToApply === true;
        });
        fillList(skippedList, services.filter(function (service) {
            return service.problem;
        }).map(function (service) {
            return '! ' + service.name + ': ' + service.problem;
        }));
        setButtons();
    }

    function takeList(answer) {
        var data = answer.data;
        var reply = data && isMapping(data.reply) ? data.reply : null;
        if (answeredOk(answer) && reply !== null && Array.isArray(reply.services)) {
            // A skipped file of a name that the main file has comes second, and is left out.
            var seen = {};
            state.services = reply.services.filter(function (service) {
                var fresh = isMapping(service) && typeof service.name === 'string' && service.name !== '' &&
                    !has(seen, service.name);
                if (fresh) {
                    seen[service.name] = true;
                }
                return fresh;
            });
            state.folder = typeof reply.folder === 'string' ? reply.folder : '';
            var changes = isMapping(data.changes) ? data.changes : {};
            state.changes = changes.allowed === true ? {allowed: true, message: ''} : {allowed: false,
                message: typeof changes.message === 'string' && changes.message !== '' ? changes.message :
                    'whether changes may be made from here is not known'};
            state.unavailable = '';
        } else {
            state.services = null;
            state.folder = '';
            state.changes = {allowed: false, message: ''};
            state.unavailable = data && data.status === 'refused' ?
                'the service registry cannot list the services: ' + data.message : answerMessage(answer);
        }
        render();
    }

    // One list at a time: a registry that does not answer must not pile them up.
    function refresh() {
        if (state.listing) {
            state.again = true;
            return;
        }
        state.listing = true;
        getJson('api/registry').then(function (answer) {
            state.listing = false;
            takeList(answer);
            if (state.again) {
                state.again = false;
                refresh();
            }
        });
    }

    function shown() {
        return !element.hidden && !document.hidden;
    }

    // ── the service form ──────────────────────────────────────────────────────────────────────────────────────

    var overlay = element.appendChild(document.createElement('div'));
    overlay.className = 'overlay';
    overlay.hidden = true;
    var form = overlay.appendChild(document.createElement('form'));
    form.className = 'name-form service-form';
    form.noValidate = true;
    form.setAttribute('role', 'dialog');
    form.setAttribute('aria-labelledby', 'registry-form-title');
    form.innerHTML =
        '<h2 id="registry-form-title"></h2>' +
        '<p class="intro"></p>' +
        '<p class="kept" hidden></p>' +
        '<p class="problem form-notice" hidden></p>' +
        '<pre class="file-text" hidden></pre>' +
        '<div class="main-fields"></div>' +
        '<label class="check-row"><input type="checkbox" id="registry-now"><span></span></label>' +
        '<button type="button" class="link fold" aria-expanded="false">Advanced</button>' +
        '<div class="advanced" hidden></div>' +
        '<p class="result" role="status" hidden></p>' +
        '<ul class="result-problems" hidden></ul>' +
        '<pre class="preview" hidden></pre>' +
        '<div class="form-buttons">' +
        '<button type="submit" class="secondary check" ' +
        'title="Ask the manager whether it would take this, and show the file it would write">Check</button>' +
        '<button type="button" class="primary save">Register</button>' +
        '<button type="button" class="secondary cancel">Cancel</button>' +
        '</div>';
    var formTitle = form.querySelector('h2');
    var intro = form.querySelector('.intro');
    var kept = form.querySelector('.kept');
    var formNotice = form.querySelector('.form-notice');
    var fileText = form.querySelector('.file-text');
    var mainFields = form.querySelector('.main-fields');
    var nowBox = form.querySelector('#registry-now');
    var nowText = form.querySelector('.check-row span');
    var foldButton = form.querySelector('.fold');
    var advanced = form.querySelector('.advanced');
    var result = form.querySelector('.result');
    var resultProblems = form.querySelector('.result-problems');
    var preview = form.querySelector('.preview');
    var checkButton = form.querySelector('.check');
    var saveButton = form.querySelector('.save');
    var cancelButton = form.querySelector('.cancel');

    // The input of each key ('name' for the name), and the line under it that shows its problems.
    var inputs = {};
    var problemLines = {};
    var choiceBoxes = {};
    var textBoxes = {};

    function textInput(id) {
        var input = document.createElement('input');
        input.type = 'text';
        input.spellcheck = false;
        input.autocomplete = 'off';
        if (id) {
            input.id = id;
        }
        return input;
    }

    function problemLine(parent, key) {
        var line = parent.appendChild(document.createElement('p'));
        line.className = 'problem';
        line.hidden = true;
        problemLines[key] = line;
        return line;
    }

    function fieldRow(parent, key, labelText, input, tip) {
        var row = parent.appendChild(document.createElement('div'));
        row.className = 'form-row';
        var label = row.appendChild(document.createElement('label'));
        label.htmlFor = input.id;
        label.textContent = labelText;
        var cell = row.appendChild(document.createElement('div'));
        cell.appendChild(input);
        problemLine(cell, key);
        if (tip) {
            label.title = tip;
            input.title = tip;
        }
        inputs[key] = input;
    }

    function section(parent, title) {
        var line = parent.appendChild(document.createElement('p'));
        line.className = 'section';
        line.textContent = title;
    }

    var nameInput = textInput('registry-name');
    nameInput.placeholder = 'camera';
    fieldRow(mainFields, 'name', 'Name', nameInput,
        'Its ProcessName and its file name: 1 to 31 letters, digits, _, - and .');
    var executableInput = textInput('registry-executable');
    executableInput.placeholder = '/opt/app/bin/server';
    fieldRow(mainFields, executableKey, 'Executable', executableInput,
        'Absolute path of the program on the manager\'s machine; the manager checks it');
    var argsInput = textInput('registry-args');
    argsInput.placeholder = '--port 8080 --name \'two words\'';
    fieldRow(mainFields, argsKey, 'Arguments', argsInput,
        'The arguments on one line, split like a shell splits them: quote an argument with spaces');
    var cwdInput = textInput('registry-cwd');
    cwdInput.placeholder = 'the manager\'s own';
    fieldRow(mainFields, cwdKey, 'Working folder', cwdInput,
        'The working directory on the manager\'s machine; empty keeps the manager\'s');

    sections.forEach(function (part) {
        section(advanced, part.title);
        part.keys.forEach(function (key) {
            var field = fieldsByKey[key];
            var input = null;
            if (field.kind === 'choice' || field.kind === 'bool') {
                input = document.createElement('select');
                input.id = 'registry-' + key;
                choiceBoxes[key] = input;
            } else {
                input = textInput('registry-' + key);
                input.placeholder = field.fallback + ' (default)';
                textBoxes[key] = input;
            }
            fieldRow(advanced, key, field.label, input, field.tip);
        });
    });

    section(advanced, 'Dependencies');
    var dependsHint = advanced.appendChild(document.createElement('p'));
    dependsHint.className = 'hint';
    dependsHint.textContent = 'Tick the services that start before this one.';
    var dependsBox = advanced.appendChild(document.createElement('div'));
    dependsBox.className = 'depends';
    inputs[dependsKey] = dependsBox;
    problemLine(advanced, dependsKey);

    section(advanced, 'Environment variables');
    var envTable = advanced.appendChild(document.createElement('table'));
    envTable.className = 'env';
    envTable.title = 'Variables set for the service, after the manager\'s own environment';
    envTable.innerHTML = '<thead><tr><th scope="col">Name</th><th scope="col">Value</th><th scope="col"></th>' +
        '</tr></thead><tbody></tbody>';
    var envBody = envTable.tBodies[0];
    inputs[environmentKey] = envTable;
    var addVariable = advanced.appendChild(document.createElement('button'));
    addVariable.type = 'button';
    addVariable.className = 'small add-variable';
    addVariable.textContent = 'Add variable';
    problemLine(advanced, environmentKey);

    var dialog = {
        open: false,
        mode: '',
        // The definition the form was filled from: its other keys are kept. null for Add, and for a skipped file.
        base: null,
        // The service edited or duplicated.
        source: '',
        // Edit of a skipped file: the whole definition is sent with replace.
        whole: false,
        busy: false,
        // Grows with each opening and closing, so that a late answer knows its dialog has gone.
        token: 0
    };

    function addOption(select, value, text) {
        var option = select.appendChild(document.createElement('option'));
        option.value = value;
        option.textContent = text;
    }

    function fillChoice(select, field, value) {
        clear(select);
        addOption(select, '', defaultPrefix + field.fallback);
        var choices = field.kind === 'bool' ? boolChoices : field.choices.map(function (choice) {
            return {value: choice, text: choice};
        });
        choices.forEach(function (choice) {
            addOption(select, choice.value, choice.text);
        });
        var known = value === '' || choices.some(function (choice) {
            return choice.value === value;
        });
        if (!known) {
            // Kept as it is unless another is chosen.
            addOption(select, value, value + ' (as written)');
        }
        select.value = value;
    }

    function fillDepends(depends) {
        clear(dependsBox);
        var known = (state.services || []).map(function (service) {
            return service.name;
        });
        var names = known.concat(depends.filter(function (name) {
            return known.indexOf(name) < 0;
        })).sort().filter(function (name, index, all) {
            return index === 0 || all[index - 1] !== name;
        }).filter(function (name) {
            return !(dialog.mode === editMode && name === dialog.source);
        });
        names.forEach(function (name) {
            var label = dependsBox.appendChild(document.createElement('label'));
            var box = label.appendChild(document.createElement('input'));
            box.type = 'checkbox';
            box.value = name;
            box.checked = depends.indexOf(name) >= 0;
            label.appendChild(document.createTextNode(name));
            if (known.indexOf(name) < 0) {
                label.className = 'unknown';
                label.title = 'The manager has no service of this name';
            }
        });
        if (names.length === 0) {
            var none = dependsBox.appendChild(document.createElement('p'));
            none.className = 'none';
            none.textContent = '(the manager has no other service)';
        }
    }

    function addEnvRow(name, value) {
        var row = envBody.appendChild(document.createElement('tr'));
        var nameBox = row.appendChild(document.createElement('td')).appendChild(textInput(''));
        nameBox.value = name;
        nameBox.setAttribute('aria-label', 'Variable name');
        var valueBox = row.appendChild(document.createElement('td')).appendChild(textInput(''));
        valueBox.value = value;
        valueBox.setAttribute('aria-label', 'Value');
        var remove = row.appendChild(document.createElement('td')).appendChild(document.createElement('button'));
        remove.type = 'button';
        remove.className = 'small';
        remove.textContent = 'Remove';
        remove.addEventListener('click', function () {
            envBody.removeChild(row);
        });
        return nameBox;
    }

    // What the fields say now.
    function readForm() {
        var read = emptyForm();
        read.name = nameInput.value.trim();
        read.values[executableKey] = executableInput.value;
        read.values[argsKey] = argsInput.value;
        read.values[cwdKey] = cwdInput.value;
        Object.keys(choiceBoxes).forEach(function (key) {
            read.values[key] = choiceBoxes[key].value;
        });
        Object.keys(textBoxes).forEach(function (key) {
            read.values[key] = textBoxes[key].value;
        });
        Array.prototype.forEach.call(dependsBox.querySelectorAll('input'), function (box) {
            if (box.checked) {
                read.depends.push(box.value);
            }
        });
        Array.prototype.forEach.call(envBody.rows, function (row) {
            var boxes = row.querySelectorAll('input');
            read.environment.push([boxes[0].value, boxes[1].value]);
        });
        return read;
    }

    function setFold(open) {
        advanced.hidden = !open;
        foldButton.setAttribute('aria-expanded', open ? 'true' : 'false');
        var count = advancedSet(readForm());
        setText(foldButton, (open ? 'Hide advanced' : 'Advanced') + (count > 0 ? ' · ' + count + ' set' : ''));
    }

    function setButtons() {
        var blocked = dialog.busy || !state.changes.allowed;
        checkButton.disabled = blocked;
        saveButton.disabled = blocked;
    }

    function showResult(text, failed, problems) {
        setText(result, text);
        result.className = failed ? 'result failed' : 'result';
        result.hidden = text === '';
        fillList(resultProblems, problems || []);
        preview.hidden = true;
    }

    function clearProblems() {
        Object.keys(problemLines).forEach(function (key) {
            problemLines[key].hidden = true;
            setText(problemLines[key], '');
            if (inputs[key]) {
                inputs[key].classList.remove('marked');
            }
        });
    }

    // fields: key -> the problems that name it.
    function showProblems(fields) {
        Object.keys(fields).forEach(function (key) {
            var line = problemLines[key];
            if (!line) {
                return;
            }
            setText(line, fields[key].join('\n'));
            line.hidden = false;
            if (inputs[key]) {
                inputs[key].classList.add('marked');
            }
            if (advancedKeys.indexOf(key) >= 0 && advanced.hidden) {
                setFold(true);
            }
        });
    }

    function introText(mode, source) {
        if (mode === editMode) {
            return 'Change the service\'s definition. The manager checks it, rewrites the service\'s file in ' +
                'services.d and reloads. Keys this form does not show are kept as they are.';
        }
        if (mode === duplicateMode) {
            return 'A new service, filled from the definition of ' + source + '. Give it a name of its own; the ' +
                'manager checks it, writes its file in services.d and reloads.';
        }
        return 'Register a new service with the manager. It checks the service on its own machine, writes its file ' +
            'in services.d and reloads. Only the fields you fill in are written.';
    }

    // definition: what show gave, or null; notice and text: why a skipped file was skipped, and what it holds.
    function openDialog(mode, definition, source, notice, text) {
        dialog.open = true;
        dialog.mode = mode;
        dialog.base = isMapping(definition) ? definition : null;
        dialog.source = source;
        dialog.whole = mode === editMode && dialog.base === null;
        dialog.busy = false;
        dialog.token += 1;
        var filled = formFromDefinition(dialog.base, mode === editMode ? source : '');

        setText(formTitle, mode === editMode ? 'Edit ' + source :
            mode === duplicateMode ? 'Duplicate ' + source : 'Add service');
        setText(intro, introText(mode, source));
        var others = otherKeys(dialog.base);
        setText(kept, others.length > 0 ? 'Also in its definition, and kept as they are: ' + others.join(', ') : '');
        kept.hidden = others.length === 0;
        var notices = [];
        if (notice) {
            notices.push(notice + (text ? '\nIt reads:' : ''));
        }
        if (!state.changes.allowed) {
            notices.push(remoteReason());
        }
        setText(formNotice, notices.join('\n\n'));
        formNotice.hidden = notices.length === 0;
        setText(fileText, text || '');
        fileText.hidden = !text;

        nameInput.value = filled.name;
        nameInput.readOnly = mode === editMode;
        executableInput.value = filled.values[executableKey];
        argsInput.value = filled.values[argsKey];
        cwdInput.value = filled.values[cwdKey];
        Object.keys(choiceBoxes).forEach(function (key) {
            fillChoice(choiceBoxes[key], fieldsByKey[key], filled.values[key]);
        });
        Object.keys(textBoxes).forEach(function (key) {
            textBoxes[key].value = filled.values[key];
        });
        fillDepends(filled.depends);
        clear(envBody);
        filled.environment.forEach(function (pair) {
            addEnvRow(pair[0], pair[1]);
        });

        if (mode === editMode) {
            setText(nowText, 'Restart now to apply');
            nowBox.checked = false;
            nowBox.parentNode.title = 'Off: a running service keeps running and is marked "restart to apply" until ' +
                'its next start. On: it restarts at once; a stopped one takes the new definition and stays stopped';
        } else {
            setText(nowText, 'Start it now');
            nowBox.checked = true;
            nowBox.parentNode.title = 'On: the service starts by its work mode. Off: it is registered and held ' +
                'until you start it';
        }
        setText(saveButton, mode === editMode ? 'Save' : 'Register');

        clearProblems();
        showResult('', false);
        setFold(false);
        setButtons();
        overlay.hidden = false;
        form.scrollTop = 0;
        (mode === editMode ? executableInput : nameInput).focus();
    }

    function closeDialog() {
        dialog.open = false;
        dialog.token += 1;
        overlay.hidden = true;
    }

    // The request the fields make: {request}, {problems} found before asking the manager, or {nothing} to send.
    function requestFor(dryRun) {
        var read = readForm();
        var built = buildDefinition(read, dialog.base);
        var problems = built.problems;
        if (dialog.mode !== editMode) {
            var why = checkName(read.name);
            if (why !== '') {
                problems.name = why;
            }
        }
        if (Object.keys(problems).length > 0) {
            return {problems: problems};
        }
        var query = dryRun ? '?dryRun=true' : '';
        if (dialog.mode !== editMode) {
            return {request: {method: 'POST', url: 'api/registry' + query, what: 'add ' + read.name,
                body: {name: read.name, definition: built.definition, start: nowBox.checked}}};
        }
        var path = 'api/registry/' + encodeURIComponent(dialog.source) + query;
        if (dialog.whole) {
            return {request: {method: 'PUT', url: path, what: 'replace ' + dialog.source,
                body: {definition: built.definition, restart: nowBox.checked}}};
        }
        var changes = changesFrom(dialog.base, built.definition);
        if (changes.count === 0 && changes.unset.length === 0) {
            return {nothing: 'Nothing changed: the form holds the definition as it is. A definition that waits ' +
                'for its restart takes effect when the service restarts.'};
        }
        var change = {restart: nowBox.checked};
        if (changes.count > 0) {
            change.set = changes.set;
        }
        if (changes.unset.length > 0) {
            change.unset = changes.unset;
        }
        return {request: {method: 'PATCH', url: path, what: 'update ' + dialog.source, body: change}};
    }

    function showReply(answer, dryRun) {
        clearProblems();
        var data = answer.data;
        if (answeredOk(answer)) {
            if (dryRun) {
                var reply = isMapping(data.reply) ? data.reply : {};
                showResult('The manager would take it, and write ' + (reply.file || 'its file') + ':', false);
                setText(preview, typeof reply.yaml === 'string' ? reply.yaml : '');
                preview.hidden = false;
                return;
            }
            closeDialog();
            showMessage(answerMessage(answer), false);
            return;
        }
        if (data && data.status === 'remoteRefused') {
            state.changes = {allowed: false, message: data.message};
            render();
        }
        var problems = problemsOf(answer);
        if (data && data.status === 'refused') {
            var fields = problemFields(data.message || '', problems, nameInput.value.trim());
            delete fields[''];
            showProblems(fields);
        }
        showResult(answerMessage(answer), true, problems);
    }

    function submit(dryRun) {
        if (dialog.busy || !state.changes.allowed) {
            return;
        }
        clearProblems();
        var made = requestFor(dryRun);
        if (made.problems) {
            var fields = {};
            Object.keys(made.problems).forEach(function (key) {
                fields[key] = [made.problems[key]];
            });
            showProblems(fields);
            showResult('Fix the fields marked in red first.', true);
            return;
        }
        if (made.nothing) {
            showResult(made.nothing, false);
            return;
        }
        var request = made.request;
        var token = dialog.token;
        dialog.busy = true;
        setButtons();
        showResult(dryRun ? 'Checking with the manager…' : 'Sending to the manager…', false);
        window.Goz.send(request.method, request.url, request.body).then(function (answer) {
            if (!dryRun) {
                refresh(); // also after no answer: the change may have been made
            }
            if (!dialog.open || dialog.token !== token) {
                // The dialog was closed meanwhile: the view says what came of it.
                if (!dryRun) {
                    showMessage(capitalized(request.what) + ': ' + answerMessage(answer), !answeredOk(answer),
                        problemsOf(answer));
                }
                return;
            }
            dialog.busy = false;
            setButtons();
            showReply(answer, dryRun);
        });
    }

    form.addEventListener('submit', function (event) {
        // Enter checks; only a click on Register or Save changes anything.
        event.preventDefault();
        submit(true);
    });
    saveButton.addEventListener('click', function () {
        submit(false);
    });
    cancelButton.addEventListener('click', closeDialog);
    overlay.addEventListener('keydown', function (event) {
        if (event.key === 'Escape') {
            closeDialog();
        }
    });
    foldButton.addEventListener('click', function () {
        setFold(advanced.hidden);
    });
    addVariable.addEventListener('click', function () {
        addEnvRow('', '').focus();
    });

    // ── the actions ───────────────────────────────────────────────────────────────────────────────────────────

    // Edit and Duplicate: read the service's definition with show, then open the form filled from it.
    function openFromDefinition(name, mode) {
        if (dialog.open) {
            return;
        }
        showMessage('Reading the definition of ' + name + '…', false);
        getJson('api/registry/' + encodeURIComponent(name)).then(function (answer) {
            var reply = answer.data && isMapping(answer.data.reply) ? answer.data.reply : null;
            if (!answeredOk(answer) || reply === null) {
                showMessage('The definition of ' + name + ' could not be read: ' + answerMessage(answer), true);
                return;
            }
            showMessage('', false);
            if (isMapping(reply.definition)) {
                openDialog(mode, reply.definition, name, '', '');
                return;
            }
            // A file of services.d that the manager skipped: the form starts from nothing but its name.
            openDialog(mode, null, name, 'The manager skipped ' + (reply.file || 'its file') + ': ' +
                (reply.problem || ''), typeof reply.fileText === 'string' ? reply.fileText : '');
        });
    }

    function sendRemove(name, force) {
        showMessage('Removing ' + name + '…', false);
        window.Goz.send('DELETE', 'api/registry/' + encodeURIComponent(name) + (force ? '?force=true' : ''))
            .then(function (answer) {
                refresh();
                if (answeredOk(answer)) {
                    showMessage(answerMessage(answer), false);
                    return;
                }
                var problems = problemsOf(answer);
                var refused = answer.data && answer.data.status === 'refused';
                var dependents = refused && !force ? dependentsOf(problems, name) : [];
                showMessage(name + ' was not removed: ' + answerMessage(answer), true, problems);
                if (dependents.length === 0) {
                    return;
                }
                var anyway = window.confirm(name + ' is needed by other services:\n\n' + dependents.map(function (d) {
                    return '• ' + d;
                }).join('\n') + '\n\nRemoved anyway, they keep running, and their next start misses it. Or change ' +
                    'their dependencies first.\n\nRemove ' + name + ' anyway?');
                if (anyway) {
                    sendRemove(name, true);
                }
            });
    }

    function removeService(service) {
        var where = service.file || 'its file in services.d';
        if (window.confirm('Remove ' + service.name + '?\n\nThe manager deletes ' + where + ' and reloads: the ' +
            'service stops and is removed.')) {
            sendRemove(service.name, false);
        }
    }

    function act(kind, service) {
        var action = actionsFor(service)[kind];
        if (!action.enabled) {
            showMessage(action.why, true);
            return;
        }
        if (kind === 'remove') {
            removeService(service);
        } else {
            openFromDefinition(service.name, kind === 'edit' ? editMode : duplicateMode);
        }
    }

    addButton.addEventListener('click', function () {
        if (!dialog.open && state.services !== null && state.changes.allowed) {
            openDialog(addMode, null, '', '', '');
        }
    });

    window.setInterval(function () {
        if (shown()) {
            refresh();
        }
    }, refreshMs);
    window.addEventListener('hashchange', function () {
        if (window.location.hash === '#registry') {
            refresh();
        }
    });
    window.addEventListener('load', refresh);
    // A change made through the page, from here or another browser, is recorded: the list may have changed.
    window.Goz.on('actions', function () {
        if (shown()) {
            refresh();
        }
    });

    window.Goz.addView({id: 'registry', title: 'Registry', element: element});
}());
