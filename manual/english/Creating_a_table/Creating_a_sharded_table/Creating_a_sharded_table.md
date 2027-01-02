# Creating a Sharded Table

> NOTE: Sharded tables work without any additional component, both on a single server and on a replication cluster. All nodes of a cluster must run a version which supports this.

Manticore allows for the creation of **sharded tables**, a special table type (`type='shard'`) that transparently fans out reads and writes across multiple underlying physical shards. This feature proves invaluable when scaling your data. You can create both local sharded tables on a single server and replicated sharded tables on a multi-node replication cluster to optimize data distribution.

Sharded tables offer several key benefits for high-performance applications:
- They deliver superior write performance by writing data to multiple shards in parallel, utilizing system resources more efficiently. This parallel writing capability enables higher indexing throughput compared to a single large table.
- Sharded tables support replication out of the box, enhancing high availability. You don't need to handle replication manually. Simply set the replication factor when creating the sharded table, and the system manages everything. This built-in replication ensures continuous data accessibility even if some nodes fail.

#### Options

- `shards='N'` — number of physical shards to create. Required. Must be a positive integer, with a maximum of 3000.
- `rf='M'` — replication factor: the number of copies kept for each shard. Required. On a single node it must be `1`; on a replication cluster it must be between 1 and the number of nodes in the cluster.
- `timeout='S'` — how long (in seconds) to wait for shard preparation during creation. Defaults to `30`. Increase it when creating many shards across many nodes. `DROP TABLE` of a replicated sharded table accepts it too and waits `120` seconds by default.

Values must be quoted (`shards='10'`, not `shards=10`). Option names are case-insensitive.

#### Creating a Local Sharded Table

To create a local sharded table, create a table as you normally would and add `shards='N'` and `rf='1'`. `shards` is the number of physical shards that will be created behind the table. `rf` is the replication factor. On a single server it must be `1`.

Here's an example that creates a table with 10 shards, with data automatically distributed across them:

```sql
CREATE TABLE local_sharded shards='10' rf='1'
```

Do not add a cluster prefix, and note that a node whose sharded tables belong to a replication cluster does not accept new local sharded tables. A `CREATE TABLE` or `DROP TABLE` interrupted by a crash leaves either the whole table or nothing: the remains are removed at the next start, and the name can be used again.

After this query you get a single sharded table with all its shards already set up. The underlying physical shards live under the `system` database and are hidden from `SHOW TABLES`; you interact with the sharded table by its public name and the system routes operations to the appropriate shards automatically.

#### Creating a Replicated Sharded Table

To protect against server outages, set up a replication cluster across the nodes you want to participate. Throughout this documentation we'll assume the cluster you created is named `c`. Add all desired nodes by following the [replication](../../Creating_a_cluster/Setting_up_replication/Setting_up_replication.md) instructions, then create the table with the desired replication factor.

For example, let's assume you have a 3-node replication cluster and want a table sharded into 10 shards with one copy of each shard on every node. With three nodes participating you set `rf='3'`:

```sql
CREATE TABLE c:cluster_sharded shards='10' rf='3'
```

After that you can work with the table by its plain name on any cluster node — `INSERT`, `SELECT`, `UPDATE`, and `DELETE` do not require the cluster prefix. The cluster prefix (`c:`) is only used for DDL such as `CREATE TABLE` and `DROP TABLE`.

The default timeout to wait for all processes of shard preparation during creation is 30 seconds. Sometimes, when creating many shards on a replication cluster with multiple nodes, it takes a bit longer due to network latency. If needed, you can increase this timeout via the `timeout` option:

```sql
CREATE TABLE c:cluster_sharded shards='10' rf='3' timeout='60'
```

If the timeout is exceeded, the table creation will fail, and you'll need to retry with a longer timeout value.

#### When nodes fail, join, or come back

On a replication cluster the daemon keeps the replicated sharded tables whole by itself. The first node of the cluster view leads this work. A change starts 5 seconds after the set of nodes stops changing, so a node which restarts quickly does not cause one.

| What happens | `rf` of 2 or more | `rf='1'` |
|---|---|---|
| A node is lost | The copies which it held are made on other nodes. Reads and writes keep working. | Nothing is moved. Statements which need a shard of that node fail until the node is back. |
| A node joins the cluster | Shards are spread over all nodes. | Shards are moved to the new node. |
| A lost node comes back | It receives shards again. What it kept from before is not used as current data. | Its shards are served again. |

- If fewer nodes are left than `rf`, nothing is moved and the table stays degraded until enough nodes are there.
- While a shard is being moved, writes to it wait until it is there. Writes to other shards are not affected. The wait grows with the size of the shard.
- A transaction which is open while the layout of its table changes fails with an error. Repeat the transaction.
- A node which held the only copy of a shard and returns with an empty data directory still joins. `SHOW SHARDING STATUS` shows that shard as `missing` and writes which need it fail: the data of that shard is lost.
- `DROP TABLE` works while shards are being moved and ends the move. A table which is still being created is not dropped: the statement fails with `is being changed, retry later`.
- A node which has a sharded table of its own with the name of one in the cluster does not join: `JOIN CLUSTER` fails and names the table. Drop it, then join.
- If the leading node fails in the middle of a change, the next node finishes it.
- A node which has lost the majority of the cluster refuses writes to sharded tables and moves nothing. It still answers reads, with what it knew last, so a reply may lack newer rows. To see that a node is in this state, run `SHOW STATUS LIKE 'cluster_<name>_status'` there: it shows `non-primary`. `SHOW SHARDING STATUS` shows the copies which the node cannot use as `inactive`.
- Each set of nodes which holds copies of the same shards forms a small replication cluster of its own. If it loses its majority, it is restarted by itself when that is safe, which is when no more than half of its nodes are gone, or when all of them answer again. A node whose copies missed an earlier restart of this kind is never the one it is restarted from. Otherwise its shards stay read-only, and the log names the missing nodes and the statement an administrator can run to restart it anyway.
- If all nodes of the cluster were killed at once, [recover the cluster](../../Creating_a_cluster/Setting_up_replication/Cluster_recovery.md#All-nodes-crashed): start it on the node which was stopped or lost last, then restart the other nodes. The leading node records changes of sharded tables in the cluster, so a node which was lost earlier usually has fewer writes of it: `SET CLUSTER ... GLOBAL 'pc.bootstrap' = 1` is refused there and names the node to start from. The shards of sharded tables choose for themselves which copy they start from, also when a node is started with `--new-cluster-force`. If the statement is run while a node does not answer, writes which only that node has are dropped when it returns.
- After a reboot, a power loss or a restart of the containers of all nodes which hold a set of shards, the positions of their copies are unknown. Those shards stay read-only until `SET CLUSTER <shard cluster> GLOBAL 'pc.bootstrap' = 1` is run on the node whose data to keep. The server log names the shard cluster and gives the statement.
- If one node of a two-node cluster lost its data directory, the other node has no majority and refuses writes. First run `SET CLUSTER c GLOBAL 'pc.bootstrap' = 1` on the node which has the data, then start the emptied node and run `JOIN CLUSTER` there. `JOIN CLUSTER` fails while the cluster has no majority. Its copies of the shards are sent to it again by themselves.
- The daemon manages these small clusters and the shard tables of a sharded table of a cluster: `ALTER CLUSTER ... ADD` and `DROP` of them, and `ALTER CLUSTER`, `DELETE CLUSTER` and `JOIN CLUSTER` on the small clusters, are refused. A copy which is out of its cluster for a moment, while it moves or joins again, takes no writes: such a write is an error, and you can send it again.
- `ALTER CLUSTER ... DROP` of a sharded table is refused. Use `DROP TABLE cluster_name:table_name` to drop it.
- After `DELETE CLUSTER` a sharded table stays on every node. Reads and writes still reach the shards on all nodes, but no shard is moved any more. `DROP TABLE table_name` then removes the table and its shards from one node only, so run it on each node.
- A copy which may lack writes is read only when no other copy of the shard answers, after all attempts of the read. A node which has answered nothing several times in a row is asked last, so such a copy is then read at once. This concerns a copy whose node has not joined the shard cluster again, is still receiving the table, or lacks rows of the cluster. A node learns this about other nodes from the ping it sends them every `ha_ping_interval` (1 second by default). For about that long after a copy falls behind or the shard cluster it belongs to is restarted, also when its node was restarted faster than one ping, a read may still return the rows the copy has. A copy which does not answer a read in time is asked again before the read goes to a copy which knows less. So after a node is lost, reads of its shards can take up to about 2 seconds for some seconds. With `ha_ping_interval = 0` a node knows this only about its own copies: other nodes may read a copy which lacks writes for as long as it stays behind.
- `DROP TABLE` needs every node of the cluster. If a node is gone for good, remove it from the list of nodes first with `ALTER CLUSTER c UPDATE nodes`. A table which was dropped while a node was away is removed from that node when it comes back and is sent the whole cluster state.

`SHOW SHARDING STATUS` shows where each shard is and whether it can be used.

#### Sharded tables created by earlier versions

Earlier versions managed sharded tables with Manticore Buddy and kept their placement in the tables `system.sharding_table`, `system.sharding_state`, and `system.sharding_queue`. After an upgrade the daemon takes these tables over, keeps their data, and removes the three tables. On a cluster this starts once every node runs the new version and is online; until then no shard is moved. Until every one of these tables is taken over, no copy of a shard is deleted and no replication cluster of shards is removed. `system.sharding_table` and `system.sharding_state` stay readable as read-only views.

#### Bulk loading a Sharded Table

A sharded table takes a [shared bulk import](../../Data_creation_and_modification/Adding_documents_to_a_table/Adding_documents_to_a_real-time_table.md#Shared-bulk-import-into-a-sharded-table) over HTTP `/bulk` or SQL: documents go straight to new disk chunks of the shards they are routed to, one chunk per shard, and become searchable at the commit.

If the node which runs `CREATE TABLE` stops before the statement ends, it removes the unfinished table when it is back.

#### Dropping a Sharded Table

To drop a sharded table, use the standard `DROP TABLE` command. In a clustered environment, specify the cluster name in the table name to properly target the table you want to drop. `IF EXISTS` is supported.

To delete a local sharded table:

```sql
DROP TABLE local_sharded
DROP TABLE IF EXISTS local_sharded
```

To delete a replicated sharded table:

```sql
DROP TABLE c:cluster_sharded
DROP TABLE IF EXISTS c:cluster_sharded
```

#### Inspecting Sharded Tables

`DESC <table>` returns the user-facing field schema of a sharded table (the columns you declared).

`SHOW CREATE TABLE <table>` returns the user-facing definition with `shards='N' rf='M'` — the internal `type='shard'` topology (the per-shard `local=`/`agent=` clauses and md5-named replication cluster) is intentionally hidden. To inspect the resolved internal topology for diagnostics, use `SHOW CREATE TABLE <table> OPTION force=1`.

Two extra commands are provided to inspect the state of the sharding subsystem:

- `SHOW SHARDING STATUS [[<cluster>:]<table>]` — lists per-shard placement and health. Without arguments it lists all sharded tables; with a table name (optionally cluster-prefixed) it filters to that table. Returned columns: `table`, `shard`, `node`, `status` (`active`/`inactive`, `pending` while the table is being created, or `missing` when a running node does not have a shard it should have), `cluster`, `replication_cluster`, `rf`, and `rf_status` (`ok`/`degraded`/`broken`).

   ```sql
   SHOW SHARDING STATUS
   SHOW SHARDING STATUS cluster_sharded
   SHOW SHARDING STATUS c:cluster_sharded
   ```

- `SHOW SHARDING MASTER` — shows which node leads changes of sharded tables: the first node of the cluster view.

   ```sql
   SHOW SHARDING MASTER
   ```

Both commands list only the tables the user is allowed to read. For a local sharded table the node is this server, the status is `active`, `rf` is `1`, and `cluster` and `replication_cluster` are empty.

The read-only tables `system.sharding_table` (which node holds which shards of which table) and `system.sharding_state` show the same information to `SELECT`.

Every empty shard takes about 1 MB of memory on each node that holds it, so 1000 shards with `rf='3'` on 3 nodes take about 1 GB on each node.

<!-- proofread -->

