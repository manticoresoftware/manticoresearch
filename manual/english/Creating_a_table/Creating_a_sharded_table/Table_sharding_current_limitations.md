# Table Sharding: Current Limitations

When working with sharded tables, be aware of the following limitations:

1. **Local Sharded Tables Come First**:
   - While a replication cluster of the node has a sharded table (created with a cluster prefix: `create table c:r ... shards='N' rf='M'`), no local sharded table (`create table s ... shards='N' rf='1'`) can be created on that node. The error names the cluster to use instead.
   - Local sharded tables that exist already stay and keep working when a cluster gets its first sharded table.
   - Once the last sharded table of the cluster is dropped, local ones can be created again.

2. **No Table Alterations**:
   - Once a sharded table is created, its structure cannot be modified with `ALTER TABLE`.
   - To change the schema, you must:
     1. Create a new sharded table with the desired structure
     2. Copy the data to the new table
     3. Drop the old table

3. **Shard Count Limit**:
   - Maximum of 3,000 shards per sharded table.
   - This limit applies regardless of cluster configuration or table size.
   - Plan your sharding strategy accordingly to stay within this limit.

4. **`rf` and `shards` Must Be Quoted Integers**:
   - Both options require a quoted numeric value (`shards='10'`, `rf='2'`); unquoted, non-numeric, empty, or fractional values are rejected.
   - On a standalone (non-clustered) server, `rf` must be `'1'`.
   - On a replication cluster, `rf` must be between `1` and the number of nodes in the cluster.

<!-- proofread -->

