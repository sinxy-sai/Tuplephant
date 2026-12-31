require_relative 'sql_helper'

describe 'cross-process row locks' do
  include SqlHelper
  before { execute('CREATE TABLE t(id INT PRIMARY KEY,v INT); INSERT INTO t VALUES(1,0),(2,0),(3,0);') }

  def begin_session(input,output)
    input.puts 'SET lock_timeout=2500; BEGIN ISOLATION LEVEL READ COMMITTED;'
    expect(2.times.map { output.gets.chomp }).to eq(%w[SET BEGIN])
  end

  it 'blocks writers, skips locked rows before LIMIT and does not block ordinary reads' do
    session do |i,o,_|
      begin_session(i,o)
      i.puts 'SELECT id FROM t ORDER BY id LIMIT 1 FOR UPDATE;'
      expect(3.times.map{ o.gets.chomp }).to eq(['id','1','SELECT 1'])
      expect(execute('SELECT v FROM t WHERE id=1;')).to include('0')
      execute('SELECT id FROM t WHERE id=1 FOR UPDATE NOWAIT;',error: 'lock not available')
      execute('SET lock_timeout=30; DELETE FROM t WHERE id=1;',error: 'lock timeout')
      expect(execute('SELECT id FROM t ORDER BY id LIMIT 1 FOR UPDATE SKIP LOCKED;')).to include('2')
      expect(Open3.capture3('./tuplephant','--checkpoint',@file)[1]).to include('active locks')
      i.puts 'ROLLBACK;'
      expect(o.gets.chomp).to eq('ROLLBACK')
      expect(execute('SELECT id FROM t WHERE id=1 FOR UPDATE NOWAIT;')).to include('1')
    end
  end

  it 'keeps shared locks across savepoints and undoes new locks and upgrades' do
    session do |i,o,_|
      begin_session(i,o)
      i.puts 'SELECT id FROM t WHERE id=1 FOR SHARE; SAVEPOINT a;'
      expect(4.times.map { o.gets.chomp }).to include('SAVEPOINT')
      expect(execute('SELECT id FROM t WHERE id=1 FOR SHARE NOWAIT;')).to include('1')
      i.puts 'UPDATE t SET v=1 WHERE id<=2;'
      expect(o.gets.chomp).to eq('UPDATE 2')
      execute('SELECT id FROM t WHERE id=1 FOR SHARE NOWAIT;', error: 'lock not available')
      i.puts 'ROLLBACK TO a;'
      expect(o.gets.chomp).to eq('ROLLBACK')
      expect(execute('SELECT id FROM t WHERE id=1 FOR SHARE NOWAIT;')).to include('1')
      execute('SELECT id FROM t WHERE id=1 FOR UPDATE NOWAIT;', error: 'lock not available')
      expect(execute('SELECT id FROM t WHERE id=2 FOR UPDATE NOWAIT;')).to include('2')
    end
  end

  it 'implements every pair of PostgreSQL row lock strengths' do
    modes = ['KEY SHARE', 'SHARE', 'NO KEY UPDATE', 'UPDATE']
    compatible = [[true, true, true, false], [true, true, false, false],
                  [true, false, false, false], [false, false, false, false]]
    modes.each_with_index do |held, i|
      session do |input, output, _|
        begin_session(input, output)
        input.puts "SELECT id FROM t WHERE id=1 FOR #{held};"
        expect(3.times.map { output.gets.chomp }).to eq(['id', '1', 'SELECT 1'])
        modes.each_with_index do |wanted, j|
          sql = "SELECT id FROM t WHERE id=1 FOR #{wanted} NOWAIT;"
          if compatible[i][j]
            expect(execute(sql)).to include('1')
          else
            execute(sql, error: 'lock not available')
          end
        end
      end
    end
  end

  it 'drops partial key locks when SKIP LOCKED skips a non-key writer' do
    session do |a, x, _|
      session do |b, y, _|
        begin_session(a, x)
        begin_session(b, y)
        a.puts 'UPDATE t SET v=7 WHERE id=1;'
        expect(x.gets.chomp).to eq('UPDATE 1')
        b.puts 'SELECT id FROM t WHERE id=1 FOR SHARE SKIP LOCKED;'
        expect(2.times.map { y.gets.chomp }).to eq(['id', 'SELECT 0'])
        a.puts 'ROLLBACK;'
        expect(x.gets.chomp).to eq('ROLLBACK')
        expect(execute('SELECT id FROM t WHERE id=1 FOR UPDATE NOWAIT;')).to include('1')
      end
    end
  end

  it 'locks only referenced parent keys and allows non-key changes' do
    execute('CREATE TABLE child(parent INT REFERENCES t(id));')
    session do |i, o, _|
      begin_session(i, o)
      i.puts 'INSERT INTO child VALUES (1);'
      expect(o.gets.chomp).to eq('INSERT 0 1')
      expect(execute('SET lock_timeout=40; UPDATE t SET v=9 WHERE id=1;')).to include('UPDATE 1')
      execute('SET lock_timeout=40; UPDATE t SET id=4 WHERE id=1;', error: 'lock timeout')
      execute('SET lock_timeout=40; DELETE FROM t WHERE id=1;', error: 'lock timeout')
      expect(execute('SET lock_timeout=40; DELETE FROM t WHERE id=2;')).to include('DELETE 1')
      i.puts 'COMMIT;'
      expect(o.gets.chomp).to eq('COMMIT')
    end
    execute('DELETE FROM t WHERE id=1;', error: 'foreign key violation')
    session do |i, o, _|
      begin_session(i, o)
      i.puts 'DELETE FROM t WHERE id=3;'
      expect(o.gets.chomp).to eq('DELETE 1')
      execute('SET lock_timeout=40; INSERT INTO child VALUES (3);', error: 'lock timeout')
    end
    expect(execute('SELECT * FROM child;')).to eq(['parent', '1', 'SELECT 1'])
  end

  it 'rechecks read committed expressions after waking a waiter' do
    session do |a,x,_|
      session do |b,y,_|
        begin_session(a,x)
        begin_session(b,y)
        a.puts 'UPDATE t SET v=3 WHERE id=1;'
        expect(x.gets.chomp).to eq('UPDATE 1')
        b.puts 'UPDATE t SET v=v+2 WHERE id=1; COMMIT;'
        expect(IO.select([y],nil,nil,0.1)).to be_nil
        a.puts 'COMMIT;'
        expect(x.gets.chomp).to eq('COMMIT')
        expect(2.times.map { y.gets.chomp }).to eq(['UPDATE 1','COMMIT'])
      end
    end
    expect(execute('SELECT v FROM t WHERE id=1;')).to include('5')
  end

  it 'evaluates assignments against the current row after a lock wait' do
    session do |a, x, _|
      session do |b, y, _|
        begin_session(a, x)
        begin_session(b, y)
        a.puts 'UPDATE t SET v=2 WHERE id=1;'
        expect(x.gets.chomp).to eq('UPDATE 1')
        b.puts 'UPDATE t SET v=10/v WHERE id=1 RETURNING v; COMMIT;'
        expect(IO.select([y], nil, nil, 0.08)).to be_nil
        a.puts 'COMMIT;'
        expect(x.gets.chomp).to eq('COMMIT')
        expect(4.times.map { y.gets.chomp }).to eq(['v','5','UPDATE 1','COMMIT'])
      end
    end
  end

  it 'releases obsolete LIMIT targets without losing pre-savepoint locks' do
    session do |a, x, _|
      session do |b, y, _|
        begin_session(a, x)
        begin_session(b, y)
        b.puts 'SELECT id FROM t WHERE id=3 FOR SHARE; SAVEPOINT s;'
        expect(4.times.map { y.gets.chomp }).to include('SAVEPOINT')
        a.puts 'UPDATE t SET v=2 WHERE id=1;'
        expect(x.gets.chomp).to eq('UPDATE 1')
        b.puts 'SELECT id FROM t WHERE v=0 ORDER BY id LIMIT 1 FOR UPDATE;'
        expect(IO.select([y], nil, nil, 0.08)).to be_nil
        a.puts 'COMMIT;'
        expect(x.gets.chomp).to eq('COMMIT')
        expect(3.times.map { y.gets.chomp }).to eq(['id','2','SELECT 1'])
        expect(execute('SELECT id FROM t WHERE id=1 FOR UPDATE NOWAIT;')).to include('1')
        execute('SELECT id FROM t WHERE id=2 FOR UPDATE NOWAIT;', error: 'lock not available')
        b.puts 'ROLLBACK TO s;'
        expect(y.gets.chomp).to eq('ROLLBACK')
        expect(execute('SELECT id FROM t WHERE id=2 FOR UPDATE NOWAIT;')).to include('2')
        execute('SELECT id FROM t WHERE id=3 FOR UPDATE NOWAIT;', error: 'lock not available')
      end
    end
  end

  it 'serializes four contending writers without starving a waiter' do
    execute('INSERT INTO t VALUES (4,0),(5,0);')
    workers = 4.times.map do |i|
      Thread.new do
        batch = "BEGIN ISOLATION LEVEL READ COMMITTED;
                 UPDATE t SET v=v+1 WHERE id=1;
                 UPDATE t SET v=v+1 WHERE id=#{i+2}; COMMIT;"
        Open3.capture3('./tuplephant', '--sql', @file,
                       stdin_data: "SET lock_timeout=5000;" + batch * 40)
      end
    end
    workers.map(&:value).each do |out, err, status|
      expect(status).to be_success, err
      expect(out.lines(chomp: true).count('COMMIT')).to eq(40)
    end
    expect(execute('SELECT v FROM t ORDER BY id;')).to eq(['v','160','40','40','40','40','SELECT 5'])
    _, err, status = Open3.capture3('./tuplephant', '--check', @file)
    expect(status).to be_success, err
  end

  it 'breaks a two-writer deadlock and releases locks on process death' do
    session do |a,x,proc|
      session do |b,y,_|
        begin_session(a,x)
        begin_session(b,y)
        a.puts 'UPDATE t SET v=1 WHERE id=1;'
        b.puts 'UPDATE t SET v=1 WHERE id=2;'
        expect([x.gets.chomp,y.gets.chomp]).to eq(['UPDATE 1','UPDATE 1'])
        a.puts 'UPDATE t SET v=1 WHERE id=2;'
        b.puts 'UPDATE t SET v=1 WHERE id=1;'
        answers = [x.gets.chomp,y.gets.chomp]
        expect(answers.count { |line| line.include?('deadlock detected') }).to eq(1)
        expect(answers).to include('UPDATE 1')
        Process.kill('KILL', proc.pid)
        proc.value
      end
    end
    expect(execute('SELECT id FROM t FOR UPDATE NOWAIT;')).to include('SELECT 3')
  end
end
