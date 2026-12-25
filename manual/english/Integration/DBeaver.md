# Integration with DBeaver

[DBeaver](https://dbeaver.io/) is a SQL client software application and a database administration tool. For MySQL databases, it applies the JDBC application programming interface to interact with them via a JDBC driver.

Manticore allows you to use DBeaver for working with data stored in Manticore tables the same way as if it was stored in a MySQL database. Currently, version 25.2.0 is tested and recommended. Other versions may work but could introduce issues.

## Settings to use

To start working with Manticore in DBeaver, follow these steps:

- Choose the `New database connection` option in DBeaver's UI
- Choose `SQL` -> `MySQL` as DBeaver's database driver
- Set the `Server host` and `Port` options corresponding to the host and port of your Manticore instance (keep the `database` field empty)
- Set `root/<empty password>` as authentication credentials


## Functions available

Since Manticore does not fully support MySQL, only a part of DBeaver's functionality is available when working with Manticore.

You will be able to:
- View, create, delete, and rename tables
- Add and drop table columns
- Insert, delete, and update column data

You will not be able to:
- Use database integrity check mechanisms (`MyISAM` will be set as the only storage engine available)
- Use MySQL procedures, triggers, events, etc.
- Manage database users
- Set other database administration options


## Data type handling

In `information_schema.columns` the columns `data_type` and `column_type` hold MySQL type names (a multi-value or vector attribute is `text`, a UUID is `varchar`), while `DESCRIBE` and `SHOW COLUMNS` show Manticore's own names.

`SELECT DISTINCT` of one or more columns works on `information_schema` tables only; it is the same as `GROUP BY` over those columns. `SELECT * FROM mysql.user` returns an empty result, so the users of Manticore are never listed there.

MySQL clients can also use the usual forms of their statements: comments, `WHERE table_schema = DATABASE()`, `LIKE` and `WHERE` in `SHOW` statements (for example `SHOW COLUMNS FROM t WHERE Field='a'`), and `SET @@session.name = value`, which is accepted and changes nothing. A `SELECT` from `information_schema` without `LIMIT` returns all rows.

`CREATE TABLE` does not accept every MySQL data type, so a column of a new table created with DBeaver has to use a Manticore type. Where the two names differ, `CREATE TABLE` does not accept the MySQL one. Use:

| MySQL type | Type to use in Manticore |
|---|---|
| `BIGINT`, `BIGINT UNSIGNED` | `bigint` |
| `INT`, `TINYINT`, `SMALLINT`, `MEDIUMINT` | `int` |
| `INT UNSIGNED`, `SMALLINT UNSIGNED`, `TINYINT UNSIGNED` | `uint` |
| `BIT` | `bit(n)`, where `n` is the number of bits |
| `BOOL`, `BOOLEAN` | `bool` |
| `FLOAT`, `DOUBLE`, `REAL`, `DECIMAL`, `NUMERIC` | `float` |
| `DATE`, `DATETIME`, `TIMESTAMP` | `timestamp` |
| `JSON` | `json` |
| `TEXT`, `LONGTEXT`, `MEDIUMTEXT`, `TINYTEXT`, `BLOB`, `LONGBLOB`, `MEDIUMBLOB`, `TINYBLOB` | `text` |
| `VARCHAR`, `LONG VARCHAR`, `CHAR`, `BINARY`, `VARBINARY`, `LONG VARBINARY` | `string` |

You can find more details about Manticore data types [here](../Creating_a_table/Data_types.md#Data-types).

### About date types

Manticore has the [`TIMESTAMP`](../Creating_a_table/Data_types.md#Timestamps) data type. `CREATE TABLE` does not accept `DATE` or `DATETIME` columns: it returns an error which tells you to use `TIMESTAMP`.

Note that the `TIME` type is not supported.

## Possible caveats

- DBeaver's `Preferences` -> `Connections` -> `Client identification` option must not be turned off or overridden.
  To work correctly with DBeaver, Manticore needs to distinguish its requests from others. For this, it uses client notification info sent by DBeaver in request headers. Disabling client notification will break that detection and, therefore, Manticore's correct functionality.

- When trying to update data in your table for the first time, you'll see the `No unique key` popup message and will be asked to define a custom unique key.
  When you get this message, perform the following steps:

  - Choose the `Custom Unique Key` option
  - Choose only the `id` column in the columns list
  - Press `Ok`

  After that, you'll be able to update your data safely.

