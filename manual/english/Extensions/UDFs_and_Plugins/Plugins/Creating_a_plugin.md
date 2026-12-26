# System plugins
## CREATE PLUGIN

```sql
CREATE PLUGIN plugin_name TYPE 'plugin_type' SONAME 'plugin_library'
```

Loads the given library (if it is not already loaded) and loads the specified plugin from it. The available plugin types include:

- `ranker`
- `index_token_filter`
- `query_token_filter`

For more information on writing plugins, please refer to the [plugins](../../../Extensions/UDFs_and_Plugins/UDFs_and_Plugins.md#Plugins) documentation.

```sql
mysql> CREATE PLUGIN myranker TYPE 'ranker' SONAME 'myplugins.so';
Query OK, 0 rows affected (0.00 sec)
```

<!-- proofread -->

