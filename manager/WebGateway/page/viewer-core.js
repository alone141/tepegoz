// The log viewer's logic, without the page: reading a log line into its fields, the store of lines, which lines are
// shown, and profiles. viewer.js draws it, viewer-events.js asks it, and page-tests/viewer-tests.html checks it.
// Written for Firefox 75, as app.js: no regex lookbehind or named groups, no replaceAll, no ?. or ??.
(function () {
    'use strict';

    // ---- Levels ----

    // From least to most severe; a level's rank is its place here. A word that is not here is a level of its own,
    // with no rank, which is never exempt.
    var levelOrder = ['TRACE', 'DEBUG', 'INFO', 'NOTICE', 'WARN', 'ERROR', 'CRITICAL', 'FATAL'];
    // The one-letter levels are the manager's own: [I] Broker: ...
    var levelWords = {
        TRC: 'TRACE', VERBOSE: 'TRACE', DBG: 'DEBUG', INF: 'INFO', WRN: 'WARN', WARNING: 'WARN', ERR: 'ERROR',
        CRIT: 'CRITICAL', FTL: 'FATAL', EMERG: 'FATAL', ALERT: 'FATAL', PANIC: 'FATAL',
        V: 'TRACE', D: 'DEBUG', I: 'INFO', N: 'NOTICE', W: 'WARN', E: 'ERROR', C: 'CRITICAL', F: 'FATAL'
    };
    // The journal's priority, for a line without a level of its own. Everything a service prints reaches the
    // journal as 6, info, so 6 and 7 give no level: such lines stay plain text.
    var priorityLevels = ['FATAL', 'FATAL', 'CRITICAL', 'ERROR', 'WARN', 'NOTICE'];

    function levelName(word) {
        var upper = String(word).trim().toUpperCase();
        return levelWords[upper] || upper;
    }

    function levelRank(name) {
        return levelOrder.indexOf(name);
    }

    // ---- Reading a line ----

    // [LEVEL] Source [Tag][Tag] the rest. The tags may be apart or together, and there may be none; so may the
    // source, which never starts with a bracket: in "[I] [vburst] pid 42 exited" vburst is a tag.
    var defaultHeader = '^\\[\\s*([A-Za-z]+)\\s*\\]\\s+(?:([^\\s\\[]\\S*)\\s*)?((?:\\[[^\\]]*\\]\\s*)*)(.*)$';
    var defaultGroups = ['level', 'source', 'tags', 'message'];
    var groupNames = ['level', 'source', 'tags', 'message'];
    // key=value, then perhaps (Name). A value in double quotes may hold spaces.
    var pairPattern = /(^|[\s,;])([A-Za-z_][A-Za-z0-9_.\-]*)=("[^"]*"|[^\s,;()]*)(?:\s*\(([^()]*)\))?/g;
    var tagPattern = /\[([^\]]*)\]/g;

    // settings: {header, groups}; groups names the regex's groups in order, from level, source, tags and message.
    // Returns null and the reason when the header cannot be used.
    function makeParser(settings) {
        var header = settings && settings.header ? settings.header : defaultHeader;
        var groups = settings && settings.groups ? settings.groups : defaultGroups;
        var pattern = null;
        try {
            pattern = new RegExp(header);
        } catch (e) {
            return {parser: null, problem: 'The header pattern is not a regular expression: ' + e.message};
        }
        for (var i = 0; i < groups.length; i += 1) {
            if (groupNames.indexOf(groups[i]) < 0) {
                return {parser: null, problem: 'Unknown group "' + groups[i] + '": use level, source, tags, message.'};
            }
        }
        return {parser: new Parser(pattern, groups), problem: ''};
    }

    function Parser(pattern, groups) {
        this.pattern = pattern;
        this.groups = groups;
    }

    // message: the line as the journal holds it; priority: the journal's, or null. Returns
    // {level, source, tags: [label...], pairs: [key, value, name, key, value, name, ...], message}.
    Parser.prototype.parse = function (message, priority) {
        var read = {level: '', source: '', tags: [], pairs: null, message: message};
        var match = this.pattern.exec(message);
        if (match !== null) {
            for (var i = 0; i < this.groups.length; i += 1) {
                var value = match[i + 1] === undefined ? '' : match[i + 1];
                if (this.groups[i] === 'level') {
                    read.level = value === '' ? '' : levelName(value);
                } else if (this.groups[i] === 'source') {
                    // "Broker:" is the source Broker.
                    read.source = value.length > 1 && value.charAt(value.length - 1) === ':' ? value.slice(0, -1) :
                        value;
                } else if (this.groups[i] === 'tags') {
                    read.tags = readTags(value);
                } else {
                    read.message = value;
                }
            }
        }
        if (read.level === '' && typeof priority === 'number' && priority >= 0 && priority < priorityLevels.length) {
            read.level = priorityLevels[priority];
        }
        read.pairs = readPairs(match !== null ? read.message : message);
        return read;
    };

    function readTags(text) {
        var tags = [];
        var match;
        tagPattern.lastIndex = 0;
        while ((match = tagPattern.exec(text)) !== null) {
            var label = match[1].trim();
            if (label !== '') {
                tags.push(label);
            }
        }
        return tags;
    }

    function readPairs(text) {
        var pairs = null;
        var match;
        pairPattern.lastIndex = 0;
        while ((match = pairPattern.exec(text)) !== null) {
            var value = match[3];
            if (value.length >= 2 && value.charAt(0) === '"' && value.charAt(value.length - 1) === '"') {
                value = value.slice(1, -1);
            }
            if (pairs === null) {
                pairs = [];
            }
            pairs.push(match[2], value, match[4] === undefined ? '' : match[4].trim());
            if (match[0] === '') {
                pairPattern.lastIndex += 1;
            }
        }
        return pairs;
    }

    // ---- Names seen ----

    // Each name seen gets a number, which the store keeps instead of the text. 0 is the empty name.
    function Names() {
        this.list = [''];
        this.index = new Map();
        this.index.set('', 0);
    }

    Names.prototype.id = function (name) {
        var id = this.index.get(name);
        if (id === undefined) {
            id = this.list.length;
            this.list.push(name);
            this.index.set(name, id);
        }
        return id;
    };

    Names.prototype.name = function (id) {
        return this.list[id];
    };

    // The tags of a line form a path in a tree: [ZMQ][PubIntercept][TX] is ZMQ > PubIntercept > TX. Node 0 is the
    // root, the node of a line without tags.
    var pathSeparator = ' > ';

    function TagTree() {
        this.nodes = [{label: '', parent: -1, path: '', depth: 0, children: []}];
        this.index = new Map();
    }

    TagTree.prototype.node = function (labels) {
        var id = 0;
        for (var i = 0; i < labels.length; i += 1) {
            var key = id + '\n' + labels[i];
            var next = this.index.get(key);
            if (next === undefined) {
                var parent = this.nodes[id];
                next = this.nodes.length;
                this.nodes.push({
                    label: labels[i],
                    parent: id,
                    path: id === 0 ? labels[i] : parent.path + pathSeparator + labels[i],
                    depth: parent.depth + 1,
                    children: []
                });
                parent.children.push(next);
                this.index.set(key, next);
            }
            id = next;
        }
        return id;
    };

    // The node of a path such as "ZMQ > PubIntercept", or -1 when no line has had it.
    TagTree.prototype.find = function (path) {
        var id = 0;
        var labels = path === '' ? [] : path.split(pathSeparator);
        for (var i = 0; i < labels.length && id >= 0; i += 1) {
            var next = this.index.get(id + '\n' + labels[i]);
            id = next === undefined ? -1 : next;
        }
        return id;
    };

    // ---- The store ----

    // A ring of at most capacity lines. Each line has a number, its seq, which only grows; the oldest leave first.
    // Fields are kept in typed arrays, by name number; the text and the pairs in plain arrays.
    function Store(capacity) {
        this.capacity = capacity;
        this.timeUs = new Float64Array(capacity);
        this.serviceId = new Uint16Array(capacity);
        this.levelId = new Uint16Array(capacity);
        this.sourceId = new Uint32Array(capacity);
        this.tagId = new Uint32Array(capacity);
        this.pid = new Int32Array(capacity);
        this.messageStart = new Uint32Array(capacity);
        this.text = new Array(capacity);
        this.pairs = new Array(capacity);
        // The message of a line whose message is not the end of its text, which only a custom header can give.
        this.messages = new Array(capacity);
        this.services = new Names();
        this.levels = new Names();
        this.sources = new Names();
        this.keys = new Names();
        this.tags = new TagTree();
        // Lines in the store for each name number; a tag node counts the lines below it too.
        this.serviceCount = [0];
        this.levelCount = [0];
        this.sourceCount = [0];
        this.tagCount = [0];
        this.next = 0;
        this.count = 0;
    }

    function addCount(counts, id, by) {
        while (counts.length <= id) {
            counts.push(0);
        }
        counts[id] += by;
    }

    Store.prototype.countLine = function (position, by) {
        addCount(this.serviceCount, this.serviceId[position], by);
        addCount(this.levelCount, this.levelId[position], by);
        addCount(this.sourceCount, this.sourceId[position], by);
        var node = this.tagId[position];
        do {
            addCount(this.tagCount, node, by);
            node = this.tags.nodes[node].parent;
        } while (node >= 0);
    };

    // line: {timeUs, service, pid, text}; read: what Parser.parse gave for the text. Returns the line's seq.
    Store.prototype.add = function (line, read) {
        var seq = this.next;
        var position = seq % this.capacity;
        if (this.count === this.capacity) {
            this.countLine(position, -1);
        } else {
            this.count += 1;
        }
        this.next += 1;

        var text = line.text;
        this.timeUs[position] = line.timeUs || 0;
        this.serviceId[position] = this.services.id(line.service || '');
        this.levelId[position] = this.levels.id(read.level);
        this.sourceId[position] = this.sources.id(read.source);
        this.tagId[position] = this.tags.node(read.tags);
        this.pid[position] = typeof line.pid === 'number' ? line.pid : 0;
        this.text[position] = text;
        var suffix = text.length >= read.message.length &&
            text.lastIndexOf(read.message) === text.length - read.message.length;
        this.messageStart[position] = suffix ? text.length - read.message.length : 0;
        this.messages[position] = suffix ? undefined : read.message;
        var pairs = null;
        if (read.pairs !== null) {
            pairs = [];
            for (var i = 0; i < read.pairs.length; i += 3) {
                pairs.push(this.keys.id(read.pairs[i]), read.pairs[i + 1], read.pairs[i + 2]);
            }
        }
        this.pairs[position] = pairs;
        this.countLine(position, 1);
        return seq;
    };

    Store.prototype.oldest = function () {
        return this.next - this.count;
    };

    Store.prototype.has = function (seq) {
        return seq >= this.next - this.count && seq < this.next;
    };

    Store.prototype.position = function (seq) {
        return seq % this.capacity;
    };

    Store.prototype.line = function (seq) {
        return this.text[seq % this.capacity];
    };

    Store.prototype.time = function (seq) {
        return this.timeUs[seq % this.capacity];
    };

    Store.prototype.message = function (seq) {
        var position = seq % this.capacity;
        var own = this.messages[position];
        return own !== undefined ? own : this.text[position].slice(this.messageStart[position]);
    };

    Store.prototype.level = function (seq) {
        return this.levels.name(this.levelId[seq % this.capacity]);
    };

    Store.prototype.source = function (seq) {
        return this.sources.name(this.sourceId[seq % this.capacity]);
    };

    Store.prototype.service = function (seq) {
        return this.services.name(this.serviceId[seq % this.capacity]);
    };

    Store.prototype.tagPath = function (seq) {
        return this.tags.nodes[this.tagId[seq % this.capacity]].path;
    };

    // The line's tag nodes from the top of its path down, without the root.
    Store.prototype.tagNodes = function (seq) {
        var nodes = [];
        var node = this.tagId[seq % this.capacity];
        while (node > 0) {
            nodes.unshift(node);
            node = this.tags.nodes[node].parent;
        }
        return nodes;
    };

    // [{key, value, name}] in the order they stand in the line.
    Store.prototype.pairList = function (seq) {
        var pairs = this.pairs[seq % this.capacity];
        var list = [];
        if (pairs) {
            for (var i = 0; i < pairs.length; i += 3) {
                list.push({key: this.keys.name(pairs[i]), value: pairs[i + 1], name: pairs[i + 2]});
            }
        }
        return list;
    };

    // The first pair of this key: {value, name}, or null.
    Store.prototype.pair = function (seq, key) {
        var pairs = this.pairs[seq % this.capacity];
        if (!pairs) {
            return null;
        }
        var id = this.keys.index.get(key);
        if (id === undefined) {
            return null;
        }
        for (var i = 0; i < pairs.length; i += 3) {
            if (pairs[i] === id) {
                return {value: pairs[i + 1], name: pairs[i + 2]};
            }
        }
        return null;
    };

    // The newest seq whose time is at most timeUs, among seq from..to; the lines are kept in the order they came,
    // which is the journal's time order, so a binary search finds it. -1 when every one is later.
    Store.prototype.lastAtOrBefore = function (timeUs, from, to) {
        var low = from;
        var high = to;
        var found = -1;
        while (low <= high) {
            var middle = Math.floor((low + high) / 2);
            if (this.timeUs[middle % this.capacity] <= timeUs) {
                found = middle;
                low = middle + 1;
            } else {
                high = middle - 1;
            }
        }
        return found;
    };

    // ---- Conditions: rules, the search, and the event view's query ----

    var fields = ['line', 'message', 'service', 'source', 'tag', 'key', 'keyName', 'level'];
    var operators = ['=', '!=', 'contains', 'not contains', 'regex', '>', '>=', '<', '<='];
    var actions = ['hide', 'show', 'highlight'];
    // An operator that says what a line is not matches a line with none of the values.
    var negative = {'!=': true, 'not contains': true};

    function numberOf(text) {
        if (typeof text !== 'string' || text.trim() === '') {
            return NaN;
        }
        return Number(text);
    }

    // The values of a field for one line: one text, or for a tag every node's path and label. null when the line
    // has no such field, such as a key it does not have.
    function fieldValues(store, seq, field, key) {
        if (field === 'line') {
            return [store.line(seq)];
        }
        if (field === 'message') {
            return [store.message(seq)];
        }
        if (field === 'service') {
            return [store.service(seq)];
        }
        if (field === 'source') {
            return [store.source(seq)];
        }
        if (field === 'level') {
            return [store.level(seq)];
        }
        if (field === 'tag') {
            var values = [];
            store.tagNodes(seq).forEach(function (node) {
                values.push(store.tags.nodes[node].path, store.tags.nodes[node].label);
            });
            return values;
        }
        var pair = store.pair(seq, key);
        if (pair === null) {
            return null;
        }
        return [field === 'keyName' ? pair.name : pair.value];
    }

    // condition: {field, key, op, value}. Returns {test(store, seq), problem}; test is null when the condition
    // cannot be used, with the reason in problem.
    function compileCondition(condition) {
        var field = condition.field;
        var op = condition.op;
        var value = condition.value === undefined || condition.value === null ? '' : String(condition.value);
        if (fields.indexOf(field) < 0) {
            return {test: null, problem: 'Unknown field "' + field + '".'};
        }
        if (operators.indexOf(op) < 0) {
            return {test: null, problem: 'Unknown comparison "' + op + '".'};
        }
        if ((field === 'key' || field === 'keyName') && !condition.key) {
            return {test: null, problem: 'Name the key.'};
        }

        var compare;
        var lower = value.toLowerCase();
        if (op === '=' || op === '!=') {
            var wanted = field === 'level' ? levelName(value) : value;
            compare = function (text) {
                return text === wanted;
            };
        } else if (op === 'contains' || op === 'not contains') {
            compare = function (text) {
                return text.toLowerCase().indexOf(lower) >= 0;
            };
        } else if (op === 'regex') {
            var pattern;
            try {
                pattern = new RegExp(value);
            } catch (e) {
                return {test: null, problem: 'Not a regular expression: ' + e.message};
            }
            compare = function (text) {
                return pattern.test(text);
            };
        } else {
            compare = orderComparison(field, op, value);
        }

        var isNegative = negative[op] === true;
        return {
            problem: '',
            test: function (store, seq) {
                var values = fieldValues(store, seq, field, condition.key);
                if (values === null) {
                    return false;
                }
                var any = false;
                for (var i = 0; i < values.length && !any; i += 1) {
                    any = compare(values[i]);
                }
                return isNegative ? !any : any;
            }
        };
    }

    // >, >=, <, <=: a level by its rank, numbers as numbers, other text in code point order.
    function orderComparison(field, op, value) {
        var sign = op === '>' ? 1 : op === '<' ? -1 : 0;
        var orEqual = op === '>=' || op === '<=';
        var below = op === '<' || op === '<=';
        function decide(difference) {
            if (difference === 0) {
                return orEqual;
            }
            if (sign !== 0) {
                return sign > 0 ? difference > 0 : difference < 0;
            }
            return below ? difference < 0 : difference > 0;
        }
        if (field === 'level') {
            var rank = levelRank(levelName(value));
            return function (text) {
                var own = levelRank(text);
                return rank >= 0 && own >= 0 && decide(own - rank);
            };
        }
        var number = numberOf(value);
        return function (text) {
            var own = numberOf(text);
            if (!isNaN(number) && !isNaN(own)) {
                return decide(own - number);
            }
            return decide(text < value ? -1 : text > value ? 1 : 0);
        };
    }

    // The search: text found in the line, without regard to case, or /a regular expression/.
    function compileSearch(text) {
        if (!text) {
            return {test: null, problem: ''};
        }
        if (text.length > 2 && text.charAt(0) === '/' && text.charAt(text.length - 1) === '/') {
            try {
                var pattern = new RegExp(text.slice(1, -1), 'i');
                return {
                    problem: '',
                    test: function (store, seq) {
                        return pattern.test(store.line(seq));
                    }
                };
            } catch (e) {
                return {test: null, problem: 'Not a regular expression: ' + e.message};
            }
        }
        var lower = text.toLowerCase();
        return {
            problem: '',
            test: function (store, seq) {
                return store.line(seq).toLowerCase().indexOf(lower) >= 0;
            }
        };
    }

    // ---- What is shown ----

    // The state the user sets, as a profile keeps it. Names, not numbers, so it survives a new store.
    function defaultState() {
        return {
            hidden: {services: [], levels: [], sources: [], tags: []},
            rules: [],
            search: {text: '', mode: 'filter'},
            exempt: {enabled: true, level: 'WARN'},
            events: {field: 'message', key: '', op: 'contains', value: '', span: 'ms', ms: 1000, lines: 20,
                     all: false, applyFilters: false}
        };
    }

    // Whether a line is shown, its highlight, and whether the search finds it, for one state. Built again when the
    // state changes; what it learns about names it keeps, so new names cost a lookup once.
    // (exempt OR (panels AND a Show rule, when there is one, AND the search)) AND no Hide rule.
    function compileView(store, state) {
        var hiddenServices = new Set(state.hidden.services);
        var hiddenLevels = new Set(state.hidden.levels);
        var hiddenSources = new Set(state.hidden.sources);
        var hiddenTags = new Set(state.hidden.tags);
        var serviceHidden = [];
        var levelHidden = [];
        var sourceHidden = [];
        var tagHidden = [];
        var problems = [];

        function cached(cache, id, decide) {
            var value = cache[id];
            if (value === undefined) {
                value = cache[id] = decide(id);
            }
            return value;
        }

        function tagIsHidden(node) {
            if (node === 0) {
                return hiddenTags.has('');
            }
            var info = store.tags.nodes[node];
            return hiddenTags.has(info.path) || (info.parent > 0 && cached(tagHidden, info.parent, tagIsHidden));
        }

        var hides = [];
        var shows = [];
        var highlights = [];
        state.rules.forEach(function (rule, index) {
            if (rule.enabled === false) {
                return;
            }
            var compiled = compileCondition(rule);
            if (compiled.test === null) {
                problems.push({rule: index, problem: compiled.problem});
                return;
            }
            var entry = {index: index, test: compiled.test, colour: rule.colour || ''};
            if (rule.action === 'hide') {
                hides.push(entry);
            } else if (rule.action === 'show') {
                shows.push(entry);
            } else if (rule.action === 'highlight') {
                highlights.push(entry);
            }
        });

        var search = compileSearch(state.search.text);
        if (search.problem !== '') {
            problems.push({rule: -1, problem: search.problem});
        }
        var filtering = search.test !== null && state.search.mode === 'filter';
        var finding = search.test !== null && state.search.mode === 'find';
        var exemptRank = state.exempt.enabled ? levelRank(levelName(state.exempt.level)) : -1;

        function passesPanels(position) {
            return !cached(serviceHidden, store.serviceId[position], function (id) {
                return hiddenServices.has(store.services.name(id));
            }) && !cached(levelHidden, store.levelId[position], function (id) {
                return hiddenLevels.has(store.levels.name(id));
            }) && !cached(sourceHidden, store.sourceId[position], function (id) {
                return hiddenSources.has(store.sources.name(id));
            }) && !cached(tagHidden, store.tagId[position], tagIsHidden);
        }

        function anyMatch(entries, seq) {
            for (var i = 0; i < entries.length; i += 1) {
                if (entries[i].test(store, seq)) {
                    return entries[i];
                }
            }
            return null;
        }

        return {
            problems: problems,
            finding: finding,
            visible: function (seq) {
                if (anyMatch(hides, seq) !== null) {
                    return false;
                }
                var position = seq % store.capacity;
                var rank = levelRank(store.levels.name(store.levelId[position]));
                if (exemptRank >= 0 && rank >= exemptRank) {
                    return true;
                }
                return passesPanels(position) && (shows.length === 0 || anyMatch(shows, seq) !== null) &&
                    (!filtering || search.test(store, seq));
            },
            // The highlight rule a shown line matches first: {index, colour}, or null.
            highlight: function (seq) {
                return anyMatch(highlights, seq);
            },
            found: function (seq) {
                return finding && search.test(store, seq);
            }
        };
    }

    // ---- Rules added from a line ----

    function sameRule(a, b) {
        return a.field === b.field && (a.key || '') === (b.key || '') && a.op === b.op &&
            String(a.value) === String(b.value) && a.action === b.action;
    }

    // Adds rule to rules unless the same one is there; returns whether it was added. A rule there but switched off
    // is switched on again.
    function addRule(rules, rule) {
        for (var i = 0; i < rules.length; i += 1) {
            if (sameRule(rules[i], rule)) {
                var wasOff = rules[i].enabled === false;
                rules[i].enabled = true;
                return wasOff;
            }
        }
        rules.push({field: rule.field, key: rule.key || '', op: rule.op, value: String(rule.value),
                    action: rule.action, enabled: true, colour: rule.colour || ''});
        return true;
    }

    // ---- Profiles ----

    function stringList(value) {
        return Array.isArray(value) ? value.filter(function (item) {
            return typeof item === 'string';
        }) : [];
    }

    // A state from what a profile file held: whatever is missing or of the wrong kind takes its default, and rules
    // that cannot be read are left out, with the reasons.
    function stateFromProfile(data) {
        var state = defaultState();
        var problems = [];
        if (data === null || typeof data !== 'object') {
            return {state: state, problems: ['The profile is not a JSON object.']};
        }
        var hidden = data.hidden && typeof data.hidden === 'object' ? data.hidden : {};
        ['services', 'levels', 'sources', 'tags'].forEach(function (name) {
            state.hidden[name] = stringList(hidden[name]);
        });
        (Array.isArray(data.rules) ? data.rules : []).forEach(function (rule, index) {
            if (rule === null || typeof rule !== 'object' || actions.indexOf(rule.action) < 0) {
                problems.push('Rule ' + (index + 1) + ' has no action: hide, show or highlight.');
                return;
            }
            var compiled = compileCondition(rule);
            if (compiled.test === null) {
                problems.push('Rule ' + (index + 1) + ': ' + compiled.problem);
                return;
            }
            state.rules.push({field: rule.field, key: typeof rule.key === 'string' ? rule.key : '', op: rule.op,
                              value: String(rule.value === undefined ? '' : rule.value), action: rule.action,
                              enabled: rule.enabled !== false,
                              colour: typeof rule.colour === 'string' ? rule.colour : ''});
        });
        if (data.search && typeof data.search === 'object') {
            state.search.text = typeof data.search.text === 'string' ? data.search.text : '';
            state.search.mode = data.search.mode === 'find' ? 'find' : 'filter';
        }
        if (data.exempt && typeof data.exempt === 'object') {
            state.exempt.enabled = data.exempt.enabled !== false;
            if (typeof data.exempt.level === 'string' && levelRank(levelName(data.exempt.level)) >= 0) {
                state.exempt.level = levelName(data.exempt.level);
            }
        }
        if (data.events && typeof data.events === 'object') {
            var events = data.events;
            var own = state.events;
            if (fields.indexOf(events.field) >= 0) {
                own.field = events.field;
            }
            if (operators.indexOf(events.op) >= 0) {
                own.op = events.op;
            }
            own.key = typeof events.key === 'string' ? events.key : '';
            own.value = typeof events.value === 'string' ? events.value : '';
            own.span = events.span === 'lines' ? 'lines' : 'ms';
            if (typeof events.ms === 'number' && events.ms > 0) {
                own.ms = events.ms;
            }
            if (typeof events.lines === 'number' && events.lines > 0) {
                own.lines = Math.floor(events.lines);
            }
            own.all = events.all === true;
            own.applyFilters = events.applyFilters === true;
        }
        return {state: state, problems: problems};
    }

    // What a profile file holds: the state, with a line per rule, so it can be edited by hand.
    function profileText(state) {
        var data = {
            format: 'tepegoz-viewer-profile',
            version: 1,
            hidden: state.hidden,
            rules: state.rules,
            search: state.search,
            exempt: state.exempt,
            events: state.events
        };
        return JSON.stringify(data, null, 2) + '\n';
    }

    // ---- Lines from a file ----

    // journalctl -o short-iso, as the page's recordings are written (local time, no zone, no host when the journal
    // has none), with or without fractions of a second and a zone:
    // 2026-12-01T14:11:55 host ident[42]: message
    var shortIsoLine = /^(\d{4})-(\d{2})-(\d{2})T(\d{2}):(\d{2}):(\d{2})(?:[.,](\d{1,6}))?([+-]\d{2}:?\d{2}|Z)?(?:\s+\S+)?\s+([^\s\[:]+)(?:\[(\d+)\])?:\s?(.*)$/;
    // logviewer's own file: HH:MM:SS.mmm message
    var clockLine = /^(\d{2}):(\d{2}):(\d{2})\.(\d{3})\s(.*)$/;

    function zoneMinutes(zone) {
        if (!zone || zone === 'Z') {
            return 0;
        }
        var digits = zone.replace(':', '');
        var minutes = Number(digits.slice(1, 3)) * 60 + Number(digits.slice(3, 5));
        return digits.charAt(0) === '-' ? -minutes : minutes;
    }

    // One line of a file: {timeUs, service, pid, text}. day: the local date the file's clock-only lines are on, as
    // milliseconds at its midnight. A line in neither form keeps the time of the line before it.
    function fileLine(text, day, previousUs) {
        var match = shortIsoLine.exec(text);
        if (match !== null) {
            var fraction = match[7] ? Number((match[7] + '000000').slice(0, 6)) : 0;
            var utcMs = Date.UTC(Number(match[1]), Number(match[2]) - 1, Number(match[3]), Number(match[4]),
                                 Number(match[5]), Number(match[6]));
            if (match[8] === undefined) {
                utcMs = new Date(Number(match[1]), Number(match[2]) - 1, Number(match[3]), Number(match[4]),
                                 Number(match[5]), Number(match[6])).getTime();
            } else {
                utcMs -= zoneMinutes(match[8]) * 60000;
            }
            return {timeUs: utcMs * 1000 + fraction, service: match[9], pid: match[10] ? Number(match[10]) : 0,
                    text: match[11]};
        }
        match = clockLine.exec(text);
        if (match !== null) {
            var ms = day + ((Number(match[1]) * 60 + Number(match[2])) * 60 + Number(match[3])) * 1000 +
                Number(match[4]);
            return {timeUs: ms * 1000, service: '', pid: 0, text: match[5]};
        }
        return {timeUs: previousUs, service: '', pid: 0, text: text};
    }

    // ---- Showing times ----

    function pad(number, width) {
        var text = String(number);
        while (text.length < width) {
            text = '0' + text;
        }
        return text;
    }

    // HH:MM:SS.mmm in the browser's time zone.
    function clockText(timeUs) {
        var date = new Date(Math.floor(timeUs / 1000));
        return pad(date.getHours(), 2) + ':' + pad(date.getMinutes(), 2) + ':' + pad(date.getSeconds(), 2) + '.' +
            pad(date.getMilliseconds(), 3);
    }

    function dateText(timeUs) {
        var date = new Date(Math.floor(timeUs / 1000));
        return date.getFullYear() + '-' + pad(date.getMonth() + 1, 2) + '-' + pad(date.getDate(), 2) + ' ' +
            clockText(timeUs) + pad(Math.floor(timeUs) % 1000, 3);
    }

    window.GozViewer = {
        levelOrder: levelOrder,
        levelName: levelName,
        levelRank: levelRank,
        defaultHeader: defaultHeader,
        defaultGroups: defaultGroups,
        fields: fields,
        operators: operators,
        actions: actions,
        pathSeparator: pathSeparator,
        makeParser: makeParser,
        Store: Store,
        compileCondition: compileCondition,
        compileSearch: compileSearch,
        compileView: compileView,
        defaultState: defaultState,
        addRule: addRule,
        stateFromProfile: stateFromProfile,
        profileText: profileText,
        fileLine: fileLine,
        clockText: clockText,
        dateText: dateText
    };
}());
