require_relative 'sql_helper'

describe 'tuple versions' do
  include SqlHelper

  before do
    execute("CREATE TABLE t(id INT PRIMARY KEY, k TEXT UNIQUE, v TEXT);
             INSERT INTO t VALUES(1,'a','one'),(2,'b','two'),(3,'c','three');
             CREATE TABLE u(v TEXT); INSERT INTO u VALUES('old');")
  end

  def verify
    _,err,status = Open3.capture3('./tuplephant','--check',@file)
    expect(status).to be_success, err
  end

  it 'preserves an old snapshot across committed updates, deletes and inserts' do
    session do |i,o,_|
      i.puts 'BEGIN ISOLATION LEVEL REPEATABLE READ;'
      expect(o.gets.chomp).to eq('BEGIN')
      execute("UPDATE t SET k='new',v='longer' WHERE id=1; DELETE FROM t WHERE id=3;
               INSERT INTO t VALUES(4,'d','four');")
      i.puts "SELECT id FROM t WHERE k='a'; SELECT id FROM t ORDER BY id; COMMIT;"
      expect(9.times.map{ o.gets.chomp }).to eq(['id','1','SELECT 1','id','1','2','3','SELECT 3','COMMIT'])
    end
    expect(execute('SELECT id FROM t ORDER BY id;')).to eq(['id','1','2','4','SELECT 3'])
    verify
  end

  it 'merges variable, indexed and keyless writes across tables and keeps independent inserts' do
    session do |i,o,_|
      i.puts "BEGIN ISOLATION LEVEL REPEATABLE READ;
              UPDATE t SET k='z',v='longer' WHERE id=1;
              DELETE FROM t WHERE id=3; INSERT INTO t VALUES(5,'e','five');
              UPDATE u SET v='changed';"
      expect(5.times.map{ o.gets.chomp }).to eq(['BEGIN','UPDATE 1','DELETE 1','INSERT 0 1','UPDATE 1'])
      execute("UPDATE t SET k='x' WHERE id=2; INSERT INTO t VALUES(4,'d','four'); INSERT INTO u VALUES('other');")
      i.puts 'COMMIT;'
      expect(o.gets.chomp).to eq('COMMIT')
    end
    expect(execute('SELECT * FROM t ORDER BY id;')).to eq(['id | k | v','1 | z | longer','2 | x | two',
      '4 | d | four','5 | e | five','SELECT 4'])
    expect(execute('SELECT * FROM u ORDER BY v;')).to eq(['v','changed','other','SELECT 2'])
    verify
  end

  it 'refreshes READ COMMITTED at each statement while retaining local versions and savepoints' do
    session do |i,o,_|
      i.puts "BEGIN ISOLATION LEVEL READ COMMITTED; UPDATE t SET v='mine' WHERE id=1; SAVEPOINT a;"
      expect(3.times.map{ o.gets.chomp }).to eq(['BEGIN','UPDATE 1','SAVEPOINT'])
      execute("UPDATE t SET v='theirs' WHERE id=2;")
      i.puts 'SELECT v FROM t ORDER BY id; DELETE FROM t WHERE id=3; ROLLBACK TO a;'
      expect(7.times.map{ o.gets.chomp }).to eq(['v','mine','theirs','three','SELECT 3','DELETE 1','ROLLBACK'])
      execute("INSERT INTO t VALUES(4,'d','four');")
      i.puts 'SELECT v FROM t ORDER BY id; COMMIT;'
      expect(7.times.map{ o.gets.chomp }).to eq(['v','mine','theirs','three','four','SELECT 4','COMMIT'])
    end
    verify
  end

  it 'validates only locked rows at repeatable read and keeps the old snapshot' do
    session do |i, o, _|
      i.puts 'BEGIN ISOLATION LEVEL REPEATABLE READ;'
      expect(o.gets.chomp).to eq('BEGIN')
      execute("UPDATE t SET v='moved to another length' WHERE id=2; INSERT INTO t VALUES (4,'d','four');")
      i.puts 'SELECT v FROM t WHERE id=1 FOR UPDATE;'
      expect(3.times.map { o.gets.chomp }).to eq(['v','one','SELECT 1'])
      i.puts 'SELECT v FROM t ORDER BY id;'
      expect(5.times.map { o.gets.chomp }).to eq(['v','one','two','three','SELECT 3'])
      i.puts "UPDATE t SET v='changed' WHERE id=1; SAVEPOINT a;"
      expect(2.times.map { o.gets.chomp }).to eq(['UPDATE 1','SAVEPOINT'])
      i.puts 'SELECT id FROM t WHERE id=2 FOR SHARE;'
      expect(o.gets).to include('serialization conflict')
      i.puts 'ROLLBACK TO a; SELECT v FROM t WHERE id=1 FOR UPDATE; COMMIT;'
      expect(5.times.map { o.gets.chomp }).to eq(['ROLLBACK','v','changed','SELECT 1','COMMIT'])
    end
    expect(execute('SELECT v FROM t ORDER BY id;')).to eq(
      ['v','changed','moved to another length','three','four','SELECT 4'])
    verify
  end

  it 'rejects a deleted row whose key and physical slot were reused before locking' do
    session do |i, o, _|
      i.puts 'BEGIN ISOLATION LEVEL REPEATABLE READ;'
      expect(o.gets.chomp).to eq('BEGIN')
      execute("DELETE FROM t WHERE id=2; INSERT INTO t VALUES(2,'b','two');")
      i.puts 'SELECT id FROM t WHERE id=2 FOR NO KEY UPDATE;'
      expect(o.gets).to include('serialization conflict')
    end
    verify
  end

  it 'validates unique keys again at publication' do
    session do |i,o,_|
      i.puts "BEGIN ISOLATION LEVEL REPEATABLE READ; INSERT INTO t VALUES (4,'e','local');"
      expect(2.times.map{ o.gets.chomp }).to eq(['BEGIN','INSERT 0 1'])
      execute("INSERT INTO t VALUES (5,'e','concurrent');")
      i.puts 'COMMIT;'
      expect(o.gets).to include('duplicate key')
    end
    expect(execute("SELECT v FROM t WHERE k='e';")).to include('concurrent')
    verify
  end

  it 'checks inbound foreign keys when merging with concurrent inserts' do
    execute('CREATE TABLE child(id INT REFERENCES t(id));')
    session do |i,o,_|
      # Commit the referencing insert after the parent's snapshot but before
      # DELETE acquires its key lock. Publication must see the new child.
      i.puts 'BEGIN ISOLATION LEVEL REPEATABLE READ;'
      expect(o.gets.chomp).to eq('BEGIN')
      execute('INSERT INTO child VALUES(1);')
      i.puts 'DELETE FROM t WHERE id=1;'
      expect(o.gets.chomp).to eq('DELETE 1')
      i.puts 'COMMIT;'
      expect(o.gets).to include('foreign key violation')
    end
    verify
  end
end
