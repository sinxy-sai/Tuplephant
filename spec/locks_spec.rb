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
