const core = globalThis[Symbol.for('tjs.internal.core')];
const mysql = core.MySQL;

const kMySQLHandle = Symbol('kMySQLHandle');

class MySQL {
    constructor() {
        this[kMySQLHandle] = new mysql();
    }

    connect(host, user, password, database, port = 3306) {
        return this[kMySQLHandle].connect(host, user, password, database, port);
    }

    query(sql) {
        return this[kMySQLHandle].query(sql);
    }

    exec(sql) {
        return this[kMySQLHandle].exec(sql);
    }

    lastInsertId() {
        return this[kMySQLHandle].lastInsertId();
    }

    affectedRows() {
        return this[kMySQLHandle].affectedRows();
    }

    escape(value) {
        return this[kMySQLHandle].escape(value);
    }

    error() {
        return this[kMySQLHandle].error();
    }

    ping() {
        return this[kMySQLHandle].ping();
    }

    close() {
        if (this[kMySQLHandle]) {
            this[kMySQLHandle].close();
            this[kMySQLHandle] = null;
        }
    }

    prepare(sql) {
        return this[kMySQLHandle].prepare(sql);
    }
}

export { MySQL };
