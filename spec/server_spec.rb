require_relative 'sql_helper'
require 'socket'

describe 'PostgreSQL simple query protocol' do
  include SqlHelper

  def server
    dir = File.dirname(@file)
    @socket = File.join(dir, '.s.PGSQL.5432')
    error, log = IO.pipe
    pid = Process.spawn('./tuplephant', '--serve', @file, dir, err: log)
    log.close
    Timeout.timeout(8) do
      expect(error.gets).to include('Tuplephant listening')
      yield
    end
  ensure
    error.close
    Process.kill('TERM', pid) rescue nil
    Process.wait(pid)
  end

  def response(socket)
    frames = []
    loop do
      type = socket.read(1)
      length = socket.read(4).unpack1('N')
      payload = socket.read(length - 4)
      frames << [type, payload]
      return frames if type == 'Z'
    end
  end

  def connect
    client = UNIXSocket.new(@socket)
    client.write([8, 80877103].pack('NN'))
    expect(client.read(1)).to eq('N')
    data = [196608].pack('N') + "user\0local\0database\0tuplephant\0\0"
    client.write([data.bytesize + 4].pack('N') + data)
    frames = response(client)
    expect(frames.first).to eq(['R', [0].pack('N')])
    params = frames.filter_map { |tag, data| data.split("\0",-1).first(2) if tag == 'S' }.to_h
    expect(params.fetch('server_version')).to include('Tuplephant')
    expect(frames.last).to eq(['Z', 'I'])
    @keys ||= {}
    @keys[client] = frames.assoc('K').last.unpack('NN')
    client
  end

  def query(client, sql)
    client.write('Q' + [sql.bytesize + 5].pack('N') + sql + "\0")
    response(client)
  end

  it 'rejects a shared socket directory' do
    dir = File.join(File.dirname(@file), 'shared')
    Dir.mkdir(dir)
    File.chmod(0755, dir)
    _, err, status = Open3.capture3('./tuplephant', '--serve', @file, dir)
    expect(status).not_to be_success
    expect(err).to include('private socket directory')
  end

  it 'speaks v3 framing, encodes NULL and rolls back a failed query batch' do
    server do
      c = connect
      expect(query(c, '   ;')).to eq([['I', ''], ['Z', 'I']])
      query(c, 'CREATE TABLE t (id INT PRIMARY KEY, s TEXT);')
      result = query(c, "INSERT INTO t VALUES (1, 'a;'); INSERT INTO t VALUES (1, 'b');")
      expect(result.assoc('E').last).to include('duplicate key')
      expect(result.last).to eq(['Z', 'I'])
      rows = query(c, 'SELECT COUNT(*), NULL, true FROM t;')
      expect(rows.map(&:first)).to eq(%w[T D C Z])
      expect(rows.assoc('D').last).to eq([3, 1].pack('nN') + '0' + [-1,1].pack('NN') + 't')
      expect(rows.assoc('C').last).to eq("SELECT 1\0")
      expect(query(c, 'BEGIN; SELECT 1/0;').last).to eq(['Z', 'E'])
      expect(query(c, 'ROLLBACK;').last).to eq(['Z', 'I'])
      c.close
    end
  end

  it 'isolates two simultaneous clients and drops unfinished writes on disconnect' do
    execute('CREATE TABLE t (n INT); INSERT INTO t VALUES (1);')
    server do
      a, b = connect, connect
      expect(query(a, 'BEGIN;').last).to eq(['Z', 'T'])
      query(b, 'UPDATE t SET n=2;')
      expect(query(a, 'SELECT n FROM t;').assoc('D').last).to end_with('1')
      query(a, 'DELETE FROM t;')
      expect(query(a, 'COMMIT;').assoc('E').last).to include('40001')
      query(a, 'ROLLBACK; BEGIN; DELETE FROM t;')
      a.close
      expect(query(b, 'SELECT n FROM t;').assoc('D').last).to end_with('2')
      b.close
    end
    expect(execute('SELECT n FROM t;')).to include('2')
  end

  it 'accepts text parameters and recovers at Sync after a bad Bind' do
    server do
      c = connect
      packet = ->(tag, data) { tag + [data.bytesize+4].pack('N') + data }
      parse = packet.call('P', "\0SELECT $1, '$1'\0" + [1,25].pack('nN'))
      bind = packet.call('B', "\0\0" + [0,1,3].pack('nnN') + "a'b" + [0].pack('n'))
      describe = packet.call('D', "P\0")
      run = packet.call('E', "\0" + [0].pack('N'))
      sync = packet.call('S', '')
      c.write(parse + bind + describe + run + sync)
      frames = response(c)
      expect(frames.map(&:first)).to eq(%w[1 2 T D C Z])
      expect(frames.assoc('D').last).to include("a'b",'$1')
      c.write(packet.call('B', "\0") + run + sync)
      expect(response(c).map(&:first)).to eq(%w[E Z])
      expect(query(c, 'SELECT 1;').last).to eq(['Z','I'])
      c.close
    end
  end

  def frame(tag, data = '')
    tag + [data.bytesize + 4].pack('N') + data
  end

  it 'rolls back COPY to a savepoint and encodes CopyData frames by row' do
    execute('CREATE TABLE t(id INT PRIMARY KEY, s TEXT)')
    server do
      c = connect
      query(c, 'BEGIN; SAVEPOINT before_load')
      c.write(frame('Q', "COPY t FROM STDIN\0") + frame('d', "7\tHi\n") + frame('c'))
      expect(response(c)).to eq([['G', [0, 2, 0, 0].pack('Cnnn')], ['C', "COPY 1\0"], ['Z', 'T']])
      result = query(c, 'COPY t TO STDOUT')
      expect(result.map(&:first)).to eq(%w[H d c C Z])
      expect(result.assoc('d').last).to eq("7\tHi\n")
      query(c, 'ROLLBACK TO before_load; COMMIT')
      expect(query(c, 'COPY t TO STDOUT').assoc('C').last).to eq("COPY 0\0")
      query(c, 'BEGIN READ ONLY')
      expect(query(c, 'COPY t FROM STDIN').assoc('E').last).to include('25006')
      c.close
    end
  end

  def parse(name, sql)
    frame('P', name + "\0" + sql + "\0" + [0].pack('n'))
  end

  def bind(name, statement)
    frame('B', name + "\0" + statement + "\0" + [0,0,0].pack('nnn'))
  end

  def fetch(name, count)
    frame('E', name + "\0" + [count].pack('N'))
  end

  it 'describes before execution, multiplexes portals, and resumes the same RETURNING result' do
    execute('CREATE TABLE t(id INT PRIMARY KEY, v INT); INSERT INTO t VALUES(1,1),(2,2),(3,3);')
    server do
      c = connect
      c.write(parse('upd','UPDATE t SET v=v+1 RETURNING id,v') + frame('D',"Supd\0") + frame('S'))
      expect(response(c).map(&:first)).to eq(%w[1 t T Z])
      expect(execute('SELECT SUM(v) FROM t;')).to include('6')
      c.write(parse('sel','SELECT 8') + bind('a','upd') + bind('b','sel') + frame('C',"Supd\0") +
        frame('D',"Pa\0") + fetch('a',1) + frame('D',"Pb\0") + fetch('b',0) +
        fetch('a',1) + fetch('a',2) + frame('C',"Pa\0") + frame('S'))
      frames = response(c)
      expect(frames.map(&:first)).to eq(%w[1 2 2 3 T D s T D C D s D C 3 Z])
      expect(frames.select { |tag,_| tag=='D' }.map { |_,data| data[-1] }).to eq(%w[2 8 3 4])
      expect(execute('SELECT SUM(v) FROM t;')).to include('9')
      c.close
    end
  end

  it 'keeps a portal across Sync in a transaction and discards it on commit' do
    execute('CREATE TABLE t(id INT); INSERT INTO t VALUES(1),(2),(3);')
    server do
      c = connect
      query(c,'BEGIN;')
      c.write(parse('s','SELECT id FROM t ORDER BY id') + bind('p','s') +
              frame('D',"Pp\0") + fetch('p',1) + frame('S'))
      expect(response(c).map(&:first)).to eq(%w[1 2 T D s Z])
      c.write(fetch('p',1) + frame('S'))
      expect(response(c).assoc('D').last).to end_with('2')
      query(c,'COMMIT;')
      c.write(fetch('p',0) + frame('S'))
      expect(response(c).assoc('E').last).to include('34000')
      c.close
    end
  end

  it 'rolls back the entire extended request group on failure and recovers at Sync' do
    execute('CREATE TABLE t(id INT PRIMARY KEY);')
    server do
      c = connect
      c.write(parse('s','INSERT INTO t VALUES(7)') + bind('a','s') + fetch('a',0) +
              bind('b','s') + fetch('b',0) + bind('ignored','s') + frame('S'))
      frames = response(c)
      expect(frames.map(&:first)).to eq(%w[1 2 C 2 E Z])
      expect(frames.assoc('E').last).to include('23505')
      expect(frames.last).to eq(['Z','I'])
      expect(query(c,'SELECT COUNT(*) FROM t;').assoc('D').last).to end_with('0')
      c.write(parse('e','SELECT 1/0') + frame('D',"Se\0") + frame('S'))
      expect(response(c).map(&:first)).to eq(%w[1 t T Z])
      c.close
    end
  end

  it 'describes a bound portal before Execute even when only a Flush follows' do
    server do
      c = connect
      c.write(parse('p','SELECT 1') + bind('x','p') + frame('D',"Px\0") + frame('H'))
      expect(3.times.map do
        tag = c.read(1)
        c.read(c.read(4).unpack1('N')-4)
        tag
      end).to eq(%w[1 2 T])
      c.write(fetch('x',0) + frame('S'))
      expect(response(c).map(&:first)).to eq(%w[D C Z])
      c.close
    end
  end

  it 'uses a backend key to cancel only the targeted waiter without closing the session' do
    execute('CREATE TABLE t(id INT PRIMARY KEY); INSERT INTO t VALUES(1);')
    server do
      a,b = connect,connect
      query(a, 'BEGIN; SELECT id FROM t FOR UPDATE;')
      query(b, 'SET lock_timeout=2500;')
      b.write(frame('Q',"DELETE FROM t;\0"))
      expect(IO.select([b],nil,nil,0.1)).to be_nil
      pid,key = @keys.fetch(b)
      [key^1,key].each do |k|
        UNIXSocket.open(@socket) do |cancel|
          cancel.write([16,80877102,pid,k].pack('NNNN'))
          expect(cancel.read).to eq('')
        end
        expect(IO.select([b],nil,nil,0.1)).to be_nil if k != key
      end
      frames = response(b)
      expect(frames.assoc('E').last).to include('57014')
      expect(frames.last).to eq(['Z','I'])
      expect(query(b,'SELECT COUNT(*) FROM t;').assoc('D').last).to end_with('1')
      query(a,'ROLLBACK;')
      a.close
      b.close
    end
  end

  it 'reports session metadata and enforces read-only transactions' do
    execute('CREATE TABLE t(id INT);')
    server do
      c = connect
      result = query(c,'SELECT current_user,current_database(),pg_backend_pid(),version();')
      expect(result.assoc('D').last).to include('local','tuplephant',@keys[c].first.to_s,'Tuplephant')
      query(c,"SET application_name='test';")
      expect(query(c,'SHOW application_name;').assoc('D').last).to end_with('test')
      expect(query(c,'START TRANSACTION ISOLATION LEVEL READ COMMITTED READ ONLY;').last).to eq(['Z','T'])
      expect(query(c,'SHOW transaction_isolation;').assoc('D').last).to end_with('read committed')
      expect(query(c,'INSERT INTO t VALUES(1);').assoc('E').last).to include('25006')
      query(c,'ROLLBACK;')
      expect(query(c,'INSERT INTO t VALUES(1);').assoc('C').last).to include('INSERT 0 1')
      c.close
    end
  end
end
