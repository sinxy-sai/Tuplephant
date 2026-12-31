require_relative 'sql_helper'

describe 'expressions and schema evolution' do
  include SqlHelper

  it 'preserves SQL three-valued logic in lists, patterns, ranges and nested reads' do
    execute("CREATE TABLE t(id INT PRIMARY KEY, label TEXT); INSERT INTO t VALUES (1,'小象'),(2,'big'),(3,NULL);")
    expect(execute("SELECT id FROM t WHERE id BETWEEN 1 AND 2 AND label LIKE '_象';")).to include('1','SELECT 1')
    expect(execute("SELECT 2 NOT IN (1,NULL), 0 BETWEEN 1 AND NULL, NULL LIKE 'x%', 'book' NOT LIKE 'b%k';")).to include('NULL | false | NULL | false')
    expect(execute("SELECT id FROM t WHERE id IN (SELECT id FROM t WHERE label LIKE 'b%' ORDER BY id LIMIT 1);")).to include('2')
    execute("SELECT id FROM t WHERE id IN (SELECT label FROM t WHERE id=0);", error: 'different types')
    execute('SELECT id FROM t WHERE id IN (SELECT * FROM t);', error: 'one column')
  end

  it 'adds literal defaults and indexes atomically with rollback on constraint failures' do
    execute("CREATE TABLE t(id INT PRIMARY KEY, name TEXT DEFAULT 'hi'); INSERT INTO t(id) VALUES (1),(2);")
    execute('ALTER TABLE t ADD COLUMN n INT UNIQUE DEFAULT 0;', error: 'duplicate key')
    execute('SELECT n FROM t;', error: 'unknown column')
    execute("ALTER TABLE t ADD amount DOUBLE PRECISION NOT NULL DEFAULT 1.5; CREATE INDEX amounts ON t(amount);")
    expect(execute("INSERT INTO t VALUES(3,DEFAULT,2) RETURNING id,name,amount;")).to include('3 | hi | 2')
    expect(execute("UPDATE t SET amount=amount*2 WHERE id=1 RETURNING amount;")).to include('3')
    expect(execute('SELECT AVG(amount),SUM(amount) FROM t WHERE amount>=1.5;')).to include('2.1666666666666665 | 6.5')
    expect(execute('DELETE FROM t WHERE id=2 RETURNING *;')).to include('2 | hi | 1.5')
    execute('UPDATE t SET amount=1e308*2.0;', error: 'overflow')
    expect(execute('SELECT name FROM t WHERE amount=3;')).to include('hi')
  end
end
