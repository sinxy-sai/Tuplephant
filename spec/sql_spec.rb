require_relative 'sql_helper'

describe 'relational storage' do
  include SqlHelper

  let(:accounts) do
    <<~SQL
      CREATE TABLE users (id INT PRIMARY KEY, name VARCHAR(12) UNIQUE NOT NULL, balance INT);
      INSERT INTO users VALUES (1, 'Alice', 1000), (2, 'Bob', 500);
    SQL
  end

  it 'exports existing leaf pages without changing the source or losing quotes' do
    old = @file + '.legacy'
    script = (1..70).map { |i| "insert #{i} o'neil #{i}@abc" }.join("\n")
    _, status = Open3.capture2('./db', old, stdin_data: script)
    expect(status).to be_success
    before = File.binread(old)
    dump, status = Open3.capture2('./tuplephant', '--export-legacy', old)
    expect(status).to be_success
    expect(File.binread(old)).to eq(before)
    execute(dump)
    expect(execute('SELECT username FROM users;').count("o'neil")).to eq(70)
  end

  it 'persists the catalog and applies both legs of a transfer atomically' do
    execute(accounts)
    execute(<<~SQL)
      BEGIN;
      UPDATE users SET balance = balance - 100 WHERE id = 1;
      UPDATE users SET balance = balance + 100 WHERE id = 2;
      COMMIT;
      BEGIN; DELETE FROM users; ROLLBACK;
    SQL
    expect(execute('SHOW TABLES; SELECT name, balance FROM users WHERE id = 2;'))
      .to eq(['table_name', 'users', 'SHOW', 'name | balance', 'Bob | 600', 'SELECT 1'])
    expect(execute('SELECT balance FROM users WHERE id = 1;')).to include('900')
  end

  it 'enforces types, NOT NULL, byte limits, unique and composite keys' do
    execute(accounts)
    execute("INSERT INTO users VALUES (3, 'C', 1), (4, 'Bob', 2);", error: 'duplicate key')
    execute("UPDATE users SET balance = '3';", error: 'type mismatch')
    execute('INSERT INTO users (id) VALUES (3);', error: 'null value')
    execute("INSERT INTO users VALUES (4, '1234567890123', 0);", error: 'too long')
    execute('CREATE TABLE stars (u INT REFERENCES users(id), r INT, PRIMARY KEY (u,r));')
    execute('INSERT INTO stars VALUES (1,2), (1,3), (2,2);')
    execute('INSERT INTO stars VALUES (1,2);', error: 'duplicate key')
    execute('INSERT INTO stars VALUES (3,4);', error: 'foreign key')
    execute('DELETE FROM users WHERE id=1;', error: 'foreign key')
    execute('UPDATE users SET id=id+10;', error: 'foreign key')
    execute('DROP TABLE users;', error: 'referenced')
    expect(execute('SELECT * FROM users;')).to include('SELECT 2')
    execute('DROP TABLE stars; DROP TABLE users; CREATE TABLE t (x INT);')
    expect(execute('SHOW TABLES;')).to eq(%w[table_name t SHOW])
  end

  it 'supports comments, quoted text, projection, arithmetic and SQL null logic' do
    out = execute(<<~SQL)
      -- text can span lines and contain semicolons
      CREATE TABLE notes (n BIGINT, b BOOLEAN, content TEXT);
      INSERT INTO notes (content, n) VALUES ('it''s; -- valid', -2);
      SELECT n * (4 - 1) AS result, content
        FROM notes WHERE b IS NULL AND NOT (n = 0) LIMIT 1;
      SELECT * FROM notes WHERE b = NULL;
      SELECT NULL OR true, NULL AND false, NULL = NULL, 2+3*4;
    SQL
    expect(out).to include("-6 | it's; -- valid", 'SELECT 0', 'true | false | NULL | 14')
    execute('SELECT nope FROM notes LIMIT 0;', error: 'unknown column')
    execute('SELECT 9223372036854775807 + 1;', error: 'overflow')
    execute('SELECT 1/0;', error: 'division by zero')
    execute('SELECT 1 trailing;', error: 'unexpected token')
  end

  it 'rejects further commands after a transaction error and rolls back on COMMIT' do
    execute(accounts)
    out = execute(<<~SQL, error: 'transaction aborted')
      BEGIN; DELETE FROM users WHERE id = 2;
      INSERT INTO users VALUES (1, 'C', 0);
      SELECT * FROM users; COMMIT;
    SQL
    expect(out).to include('ROLLBACK')
    expect(execute('SELECT * FROM users;')).to include('SELECT 2')
    execute('BEGIN; DROP TABLE users;')
    expect(execute('SELECT * FROM users;')).to include('SELECT 2')
  end

  it 'handles more than 64 heap pages, row growth and slot reuse' do
    execute('CREATE TABLE t (id INT PRIMARY KEY, v TEXT);')
    values = (1..160).map { |i| "(#{i}, '#{'y' * 1600}')" }.join(',')
    execute("INSERT INTO t VALUES #{values};")
    execute("UPDATE t SET v = '#{'x' * 3000}' WHERE id >= 150; DELETE FROM t WHERE id < 100;")
    expect(execute('SELECT id FROM t;').sort).to eq(['id', 'SELECT 61', *(100..160).map(&:to_s)].sort)
    execute("INSERT INTO t VALUES (1, '#{'x' * 4100}');", error: 'row too large')
  end

  it 'retains the last complete commit on process death and ignores torn tails' do
    execute(accounts)
    session do |input, output, process|
      input.puts 'BEGIN; DELETE FROM users;'
      expect(output.gets).to eq("BEGIN\n")
      expect(output.gets).to eq("DELETE 2\n")
      Process.kill('KILL', process.pid)
      process.value
    end
    expect(execute('SELECT * FROM users;')).to include('SELECT 2')
    before = File.binread(@file)
    execute('DELETE FROM users;')
    after = File.binread(@file)
    [1, 11, 12, 250, after.size - before.size - 1].each do |partial|
      File.binwrite(@file, after.byteslice(0, before.size + partial))
      expect(execute('SELECT * FROM users;')).to include('SELECT 2')
      execute("INSERT INTO users VALUES (3,'C',1);")
      expect(execute('SELECT * FROM users;')).to include('SELECT 3')
    end
  end

  it 'rejects corrupt complete frames and unrelated files without overwriting them' do
    execute(accounts)
    bytes = File.binread(@file)
    bytes.setbyte(128, bytes.getbyte(128) ^ 1)
    File.binwrite(@file, bytes)
    execute('DROP TABLE users;', error: 'checksum')
    expect(File.binread(@file)).to eq(bytes)
    File.write(@file, 'unknown')
    execute('CREATE TABLE t(x INT);', error: 'unrecognized')
    expect(File.read(@file)).to eq('unknown')
  end

  it 'keeps a stable snapshot and refuses a stale write from another process' do
    execute(accounts)
    session do |input, output, _|
      input.puts 'BEGIN;'
      expect(output.gets).to eq("BEGIN\n")
      execute('UPDATE users SET balance = 5 WHERE id = 1;')
      input.puts 'SELECT balance FROM users WHERE id=1;'
      expect(3.times.map { output.gets.chomp }).to eq(['balance','1000','SELECT 1'])
      input.puts 'UPDATE users SET balance = 20;'
      expect(output.gets).to eq("UPDATE 2\n")
      input.puts 'COMMIT;'
      expect(output.gets).to include('serialization conflict')
    end
    expect(execute('SELECT balance FROM users WHERE id=1;')).to include('5')
  end
end
