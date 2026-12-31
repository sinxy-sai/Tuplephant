require_relative 'sql_helper'

describe 'isolation and savepoints' do
  include SqlHelper

  before { execute('CREATE TABLE t(id INT PRIMARY KEY, v INT); INSERT INTO t VALUES (1,0),(2,0);') }

  it 'restores data, index roots, schema and transaction status after a statement error' do
    out = execute(<<~SQL, error: 'duplicate key')
      BEGIN; CREATE TABLE u(x INT); SAVEPOINT a;
      INSERT INTO t VALUES (3,0); SAVEPOINT a;
      DROP TABLE u; INSERT INTO t VALUES (3,9);
      ROLLBACK TO a; RELEASE SAVEPOINT a; SELECT v FROM t WHERE id=3;
      ROLLBACK TO SAVEPOINT a; INSERT INTO u VALUES (2); COMMIT;
    SQL
    expect(out).to include('SELECT 1','COMMIT')
    expect(execute('SELECT id FROM t WHERE id=3;')).to include('SELECT 0')
    expect(execute('SELECT * FROM u;')).to include('2')
  end

  def concurrent(mode,other)
    session do |input,output,_|
      input.puts "BEGIN ISOLATION LEVEL #{mode}; UPDATE t SET v=7 WHERE id=1;"
      expect(output.gets).to eq("BEGIN\n")
      expect(output.gets).to eq("UPDATE 1\n")
      execute(other)
      input.puts 'SELECT v FROM t WHERE id=2;'
      expect(3.times.map { output.gets.chomp }).to eq(['v','0','SELECT 1'])
      input.puts 'COMMIT;'
      return output.gets.chomp
    end
  end

  it 'merges disjoint fixed-size changes on the same page at repeatable read' do
    expect(concurrent('REPEATABLE READ','UPDATE t SET v=1 WHERE id=2; UPDATE t SET v=v+1 WHERE id=2;')).to eq('COMMIT')
    expect(execute('SELECT v FROM t ORDER BY id;')).to eq(['v','7','2','SELECT 2'])
  end

  it 'detects a row changed and then changed back' do
    session do |input,output,_|
      input.puts 'BEGIN ISOLATION LEVEL REPEATABLE READ;'
      expect(output.gets.chomp).to eq('BEGIN')
      # The writer now holds an exclusive row lock until transaction end.
      # Exercise ABA between snapshot acquisition and the first local write.
      execute('UPDATE t SET v=1 WHERE id=1; UPDATE t SET v=0 WHERE id=1;')
      input.puts 'UPDATE t SET v=7 WHERE id=1 RETURNING id;'
      expect(output.gets).to include('serialization conflict')
      input.puts 'ROLLBACK;'
      expect(output.gets.chomp).to eq('ROLLBACK')
    end
    expect(execute('SELECT v FROM t WHERE id=1;')).to include('0')
  end

  it 'rejects even disjoint intervening writes at serializable' do
    expect(concurrent('SERIALIZABLE','UPDATE t SET v=1 WHERE id=2;')).to include('serialization conflict')
  end
end
